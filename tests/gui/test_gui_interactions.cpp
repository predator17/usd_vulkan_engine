#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "ImGuiFileDialog.h"
#include "app/application.hpp"
#include "app/cli_options.hpp"
#include "camera/camera.hpp"
#include "imgui.h"
#include "imgui_internal.h"
#include "render/gi/gi_types.hpp"
#include "render/gi/temporal_upscaler.hpp"
#include "render/renderer.hpp"
#include "render/vulkan_context.hpp"
#include "render/vulkan_swapchain.hpp"
#include "scene/scene.hpp"
#include "ui/imgui_context.hpp"
#include "ui/imgui_ui.hpp"

#include <GLFW/glfw3.h>
#include <glm/glm.hpp>
#include <glm/gtc/constants.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using Catch::Approx;
using usd_vk::Application;
using usd_vk::Camera;
using usd_vk::CliOptions;
using usd_vk::DebugView;
using usd_vk::ImGuiUI;
using usd_vk::RenderMode;
using usd_vk::Renderer;
using usd_vk::Scene;
using usd_vk::TonemapMode;
using usd_vk::UpscalerBackend;
using usd_vk::UpscalerConfig;
using usd_vk::ViewportDragMode;
using usd_vk::VulkanContext;

namespace {

constexpr int kGuiWidth  = 1280;
constexpr int kGuiHeight = 720;

std::filesystem::path dataPath(const char* relPath) {
    return std::filesystem::path(TEST_DATA_DIR) / relPath;
}

std::filesystem::path scenePath(const char* filename) {
    return std::filesystem::path(TEST_DATA_DIR) / "scenes" / filename;
}

struct ImageMetrics {
    float meanLum       = 0.0f;
    uint32_t nonFinite  = 0u;
    uint32_t pixelCount = 0u;
};

ImageMetrics analyzeHDR(const std::vector<float>& rgba) {
    ImageMetrics m{};
    double lumSum = 0.0;
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
        const float r = rgba[i + 0];
        const float g = rgba[i + 1];
        const float b = rgba[i + 2];
        if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
            ++m.nonFinite;
            continue;
        }
        lumSum += 0.2126 * r + 0.7152 * g + 0.0722 * b;
        ++m.pixelCount;
    }
    if (m.pixelCount > 0) {
        m.meanLum = static_cast<float>(lumSum / static_cast<double>(m.pixelCount));
    }
    return m;
}

float meanAbsDiffRGBA8(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.size() != b.size() || a.empty()) {
        return 0.0f;
    }
    double sum = 0.0;
    size_t count = 0;
    for (size_t i = 0; i + 3 < a.size(); i += 4) {
        sum += std::abs(static_cast<int>(a[i + 0]) - static_cast<int>(b[i + 0]));
        sum += std::abs(static_cast<int>(a[i + 1]) - static_cast<int>(b[i + 1]));
        sum += std::abs(static_cast<int>(a[i + 2]) - static_cast<int>(b[i + 2]));
        count += 3;
    }
    return (count > 0) ? static_cast<float>(sum / (static_cast<double>(count) * 255.0)) : 0.0f;
}

float meanAbsDiffHDR(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.size() != b.size() || a.empty()) {
        return 0.0f;
    }
    double sum = 0.0;
    size_t count = 0;
    for (size_t i = 0; i + 3 < a.size(); i += 4) {
        for (size_t c = 0; c < 3; ++c) {
            const float va = a[i + c];
            const float vb = b[i + c];
            if (std::isfinite(va) && std::isfinite(vb)) {
                sum += std::abs(va - vb);
                ++count;
            }
        }
    }
    return (count > 0) ? static_cast<float>(sum / static_cast<double>(count)) : 0.0f;
}

size_t totalSceneTriangles(const Scene& scene) {
    size_t tris = 0;
    for (const auto& mesh : scene.getMeshes()) {
        tris += mesh.getTriangleCount();
    }
    return tris;
}

void stepFrames(Application& app, int count, float fixedDt = 1.0f / 60.0f) {
    for (int i = 0; i < count; ++i) {
        REQUIRE(app.stepSingleFrame(fixedDt));
    }
}

void performMultiStepDrag(Application& app,
                          int button,
                          int mods,
                          double x0,
                          double y0,
                          double dxTotal,
                          double dyTotal,
                          int steps,
                          ViewportDragMode expectedMode) {
    app.simulateCursorPos(x0, y0);
    REQUIRE(app.stepSingleFrame(1.0f / 60.0f));
    app.simulateMouseButton(button, GLFW_PRESS, mods);
    REQUIRE(app.getActiveDragMode() == expectedMode);
    REQUIRE(app.isMouseDragging());

    for (int i = 1; i <= steps; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(steps);
        app.simulateCursorPos(x0 + dxTotal * t, y0 + dyTotal * t);
        REQUIRE(app.stepSingleFrame(1.0f / 60.0f));
    }

    app.simulateMouseButton(button, GLFW_RELEASE, mods);
    REQUIRE(app.getActiveDragMode() == ViewportDragMode::None);
    REQUIRE_FALSE(app.isMouseDragging());
}

void clickAt(Application& app, float x, float y) {
    app.simulateCursorPos(static_cast<double>(x), static_cast<double>(y));
    app.stepSingleFrame(1.0f / 60.0f);
    app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    app.stepSingleFrame(1.0f / 60.0f);
    app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
    app.stepSingleFrame(1.0f / 60.0f);
}

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(std::filesystem::path p) : path(std::move(p)) {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

} // namespace

// ============================================================================
// Scenario 1: Maya Tumble (Alt+LMB & plain LMB) + Live Pixel Rotation Change
// ============================================================================

TEST_CASE("GUI Scenario 1: Maya Tumble (Alt+LMB & plain LMB), 360-deg wrap, pole clamp & live pixel delta",
          "[gui][maya][tumble]") {
    Application app;
    REQUIRE(app.initialize("GUI_Test_Tumble", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true));
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));
    stepFrames(app, 6);

    Camera* cam   = app.getCamera();
    Renderer* ren = app.getRenderer();
    VulkanContext* ctx = app.getVulkanContext();
    REQUIRE(cam != nullptr);
    REQUIRE(ren != nullptr);
    REQUIRE(ctx != nullptr);

    // Move cursor to open viewport center (away from Stats & PlaybackControls)
    const double cx = 760.0;
    const double cy = 360.0;
    app.simulateCursorPos(cx, cy);
    stepFrames(app, 2);
    REQUIRE_FALSE(ImGui::GetIO().WantCaptureMouse);

    uint32_t w = 0, h = 0;
    std::vector<uint8_t> imgBefore;
    REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgBefore));
    REQUIRE(w == static_cast<uint32_t>(kGuiWidth));
    REQUIRE(h == static_cast<uint32_t>(kGuiHeight));

    // 1. Alt+LMB multi-step drag RIGHT -> azimuth decreases (object front rotates RIGHT)
    const float azBefore = cam->getAzimuth();
    performMultiStepDrag(app, GLFW_MOUSE_BUTTON_LEFT, GLFW_MOD_ALT,
                         cx, cy, +120.0, 0.0, 6, ViewportDragMode::Tumble);
    REQUIRE(cam->getAzimuth() == Approx(azBefore - 120.0f * Camera::kDefaultTumbleSensitivity).margin(1e-4f));

    stepFrames(app, 4);
    std::vector<uint8_t> imgAfterRight;
    REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgAfterRight));
    const float diffRight = meanAbsDiffRGBA8(imgBefore, imgAfterRight);
    SPDLOG_INFO("GUI Scenario 1: Alt+LMB tumble right pixel diff = {:.4f}", diffRight);
    REQUIRE(diffRight > 0.015f);

    // 2. Plain LMB multi-step drag LEFT -> azimuth increases back
    const float azMid = cam->getAzimuth();
    performMultiStepDrag(app, GLFW_MOUSE_BUTTON_LEFT, 0,
                         cx + 120.0, cy, -120.0, 0.0, 6, ViewportDragMode::Tumble);
    REQUIRE(cam->getAzimuth() == Approx(azMid + 120.0f * Camera::kDefaultTumbleSensitivity).margin(1e-4f));
    REQUIRE(cam->getAzimuth() == Approx(azBefore).margin(1e-3f));

    // 3. Alt+LMB drag DOWN -> elevation increases; plain LMB drag UP -> elevation decreases
    const float elBefore = cam->getElevation();
    performMultiStepDrag(app, GLFW_MOUSE_BUTTON_LEFT, GLFW_MOD_ALT,
                         cx, cy, 0.0, +80.0, 4, ViewportDragMode::Tumble);
    REQUIRE(cam->getElevation() > elBefore + 0.1f);

    const float elAfterDown = cam->getElevation();
    performMultiStepDrag(app, GLFW_MOUSE_BUTTON_LEFT, 0,
                         cx, cy + 80.0, 0.0, -140.0, 4, ViewportDragMode::Tumble);
    REQUIRE(cam->getElevation() < elAfterDown - 0.2f);

    // 4. Full 360-degree horizontal orbit
    app.resetCameraToSceneDefault();
    stepFrames(app, 2);
    const glm::vec3 posStart = cam->getPosition();
    const double fullTurnPx  = static_cast<double>(glm::two_pi<float>() / Camera::kDefaultTumbleSensitivity);
    performMultiStepDrag(app, GLFW_MOUSE_BUTTON_LEFT, GLFW_MOD_ALT,
                         cx, cy, fullTurnPx, 0.0, 12, ViewportDragMode::Tumble);
    REQUIRE(cam->getPosition().x == Approx(posStart.x).margin(5e-3f));
    REQUIRE(cam->getPosition().y == Approx(posStart.y).margin(5e-3f));
    REQUIRE(cam->getPosition().z == Approx(posStart.z).margin(5e-3f));

    // 5. Pole clamp safety (extreme vertical drag up and down)
    const float maxElevRad = glm::radians(Camera::kMaxElevationDegrees);
    performMultiStepDrag(app, GLFW_MOUSE_BUTTON_LEFT, GLFW_MOD_ALT,
                         cx, cy, 0.0, +50000.0, 4, ViewportDragMode::Tumble);
    REQUIRE(cam->getElevation() == Approx(maxElevRad).margin(1e-4f));
    stepFrames(app, 2);

    performMultiStepDrag(app, GLFW_MOUSE_BUTTON_LEFT, GLFW_MOD_ALT,
                         cx, cy, 0.0, -100000.0, 4, ViewportDragMode::Tumble);
    REQUIRE(cam->getElevation() == Approx(-maxElevRad).margin(1e-4f));
    stepFrames(app, 2);

    std::vector<float> hdr;
    REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
    const ImageMetrics m = analyzeHDR(hdr);
    REQUIRE(m.nonFinite == 0u);
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    app.shutdown();
}

// ============================================================================
// Scenario 2: Maya Track/Pan (Alt+MMB & MMB) + Dolly (Alt+RMB & Scroll) + F/A/Home
// ============================================================================

TEST_CASE("GUI Scenario 2: Maya Track/Pan, Exponential Dolly, Scroll Wheel & F/A/Home framing",
          "[gui][maya][track][dolly]") {
    Application app;
    REQUIRE(app.initialize("GUI_Test_TrackDolly", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true));
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));
    stepFrames(app, 4);

    Camera* cam        = app.getCamera();
    Renderer* ren      = app.getRenderer();
    VulkanContext* ctx = app.getVulkanContext();

    const glm::vec3 authoredPos    = cam->getPosition();
    const glm::vec3 authoredTarget = cam->getTarget();

    const double cx = 760.0;
    const double cy = 360.0;
    app.simulateCursorPos(cx, cy);
    stepFrames(app, 2);
    REQUIRE_FALSE(ImGui::GetIO().WantCaptureMouse);

    // 1. Alt+MMB Track (+100, +60): verify exact 1:1 Maya screen-space pan direction & scale
    {
        const glm::vec3 targetBefore = cam->getTarget();
        const glm::vec3 camRight     = cam->getRight();
        const glm::vec3 camUp        = cam->getCameraUp();
        const float rBefore          = cam->getRadius();
        const float fovY             = ren->getCameraFovY();
        const float expectedScale    = (2.0f * rBefore * std::tan(glm::radians(fovY) * 0.5f)) /
                                       static_cast<float>(kGuiHeight);

        uint32_t w = 0, h = 0;
        std::vector<uint8_t> imgBefore;
        REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgBefore));

        performMultiStepDrag(app, GLFW_MOUSE_BUTTON_MIDDLE, GLFW_MOD_ALT,
                             cx, cy, +100.0, +60.0, 5, ViewportDragMode::Track);

        const glm::vec3 expectedTarget =
            targetBefore - camRight * (100.0f * expectedScale) + camUp * (60.0f * expectedScale);
        REQUIRE(cam->getTarget().x == Approx(expectedTarget.x).margin(5e-3f));
        REQUIRE(cam->getTarget().y == Approx(expectedTarget.y).margin(5e-3f));
        REQUIRE(cam->getTarget().z == Approx(expectedTarget.z).margin(5e-3f));

        stepFrames(app, 3);
        std::vector<uint8_t> imgAfter;
        REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgAfter));
        REQUIRE(meanAbsDiffRGBA8(imgBefore, imgAfter) > 0.01f);

        // Plain MMB reverse pan returns to original target
        performMultiStepDrag(app, GLFW_MOUSE_BUTTON_MIDDLE, 0,
                             cx + 100.0, cy + 60.0, -100.0, -60.0, 5, ViewportDragMode::Track);
        REQUIRE(cam->getTarget().x == Approx(targetBefore.x).margin(5e-3f));
        REQUIRE(cam->getTarget().y == Approx(targetBefore.y).margin(5e-3f));
        REQUIRE(cam->getTarget().z == Approx(targetBefore.z).margin(5e-3f));
    }

    // 2. Alt+RMB Dolly IN / OUT & Scroll Wheel Zoom IN / OUT
    {
        const float r0 = cam->getRadius();
        performMultiStepDrag(app, GLFW_MOUSE_BUTTON_RIGHT, GLFW_MOD_ALT,
                             cx, cy, +120.0, 0.0, 4, ViewportDragMode::Dolly);
        const float expectedIn = r0 * std::exp(-120.0f * Camera::kDefaultDollySensitivity);
        REQUIRE(cam->getRadius() == Approx(expectedIn).margin(1e-3f));
        REQUIRE(cam->getRadius() < r0);

        performMultiStepDrag(app, GLFW_MOUSE_BUTTON_RIGHT, 0,
                             cx + 120.0, cy, -120.0, 0.0, 4, ViewportDragMode::Dolly);
        REQUIRE(cam->getRadius() == Approx(r0).margin(1e-3f));

        // Scroll wheel UP = dolly IN, DOWN = dolly OUT
        app.simulateCursorPos(cx, cy);
        stepFrames(app, 1);
        app.simulateScroll(+3.0);
        REQUIRE(cam->getRadius() < r0);
        app.simulateScroll(-3.0);
        REQUIRE(cam->getRadius() == Approx(r0).margin(1e-3f));
    }

    // 3. 'F' & 'A' Frame Scene Bounds + 'Home' Reset to Authored USD Camera
    {
        const glm::vec3 sceneCenter = 0.5f * (app.getScene()->getMinBounds() + app.getScene()->getMaxBounds());

        // Move far away first
        performMultiStepDrag(app, GLFW_MOUSE_BUTTON_MIDDLE, GLFW_MOD_ALT,
                             cx, cy, +300.0, +200.0, 3, ViewportDragMode::Track);
        REQUIRE(glm::length(cam->getTarget() - sceneCenter) > 0.3f);

        // Press 'F' -> frames scene bounds
        app.simulateKey(GLFW_KEY_F, GLFW_PRESS, 0);
        app.simulateKey(GLFW_KEY_F, GLFW_RELEASE, 0);
        stepFrames(app, 2);
        REQUIRE(cam->getTarget().x == Approx(sceneCenter.x).margin(1e-3f));
        REQUIRE(cam->getTarget().y == Approx(sceneCenter.y).margin(1e-3f));
        REQUIRE(cam->getTarget().z == Approx(sceneCenter.z).margin(1e-3f));

        // Move away again, press 'A' -> frames full scene bounds
        performMultiStepDrag(app, GLFW_MOUSE_BUTTON_MIDDLE, 0,
                             cx, cy, -250.0, -150.0, 3, ViewportDragMode::Track);
        app.simulateKey(GLFW_KEY_A, GLFW_PRESS, 0);
        app.simulateKey(GLFW_KEY_A, GLFW_RELEASE, 0);
        stepFrames(app, 2);
        REQUIRE(cam->getTarget().x == Approx(sceneCenter.x).margin(1e-3f));
        REQUIRE(cam->getTarget().y == Approx(sceneCenter.y).margin(1e-3f));
        REQUIRE(cam->getTarget().z == Approx(sceneCenter.z).margin(1e-3f));

        // Press 'Home' -> restores authored USD MainCamera pose
        app.simulateKey(GLFW_KEY_HOME, GLFW_PRESS, 0);
        app.simulateKey(GLFW_KEY_HOME, GLFW_RELEASE, 0);
        stepFrames(app, 2);
        REQUIRE(cam->getPosition().x == Approx(authoredPos.x).margin(5e-3f));
        REQUIRE(cam->getPosition().y == Approx(authoredPos.y).margin(5e-3f));
        REQUIRE(cam->getPosition().z == Approx(authoredPos.z).margin(5e-3f));
        REQUIRE(cam->getTarget().x == Approx(authoredTarget.x).margin(5e-3f));
        REQUIRE(cam->getTarget().y == Approx(authoredTarget.y).margin(5e-3f));
        REQUIRE(cam->getTarget().z == Approx(authoredTarget.z).margin(5e-3f));
    }

    REQUIRE(ctx->getValidationErrorCount() == 0u);
    app.shutdown();
}

// ============================================================================
// Scenario 3: Live Interactive Viewport Resize & Minimize/Restore (Native + TAAU 0.67x)
// ============================================================================

TEST_CASE("GUI Scenario 3: Live Viewport Resize & 0x0 Minimize/Restore (Native & TAAU 0.67x)",
          "[gui][resize][taau]") {
    Application app;
    app.setIniPersistenceEnabled(false);
    // Use a real live mapped GLFW window so X11/Vulkan WSI performs genuine interactive swapchain resizes
    REQUIRE(app.initialize("GUI_Test_Resize", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/false));
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));
    stepFrames(app, 4);

    Renderer* ren      = app.getRenderer();
    VulkanContext* ctx = app.getVulkanContext();
    Camera* cam        = app.getCamera();

    auto verifySize = [&](uint32_t expectedW, uint32_t expectedH, bool expectUpscaled) {
        app.simulateFramebufferResize(expectedW, expectedH);
        stepFrames(app, 4);

        const vk::Extent2D swapExt = ctx->getSwapchain().getExtent();
        REQUIRE(swapExt.width == expectedW);
        REQUIRE(swapExt.height == expectedH);
        REQUIRE(cam->getViewportWidth() == expectedW);
        REQUIRE(cam->getViewportHeight() == expectedH);

        const vk::Extent2D renderExt = ren->getInternalRenderExtent();
        if (expectUpscaled) {
            REQUIRE(ren->isUpscalerActive());
            REQUIRE(renderExt.width < expectedW);
            REQUIRE(renderExt.height < expectedH);
            REQUIRE(renderExt.width >= expectedW / 2u);
            REQUIRE(renderExt.height >= expectedH / 2u);
        } else {
            REQUIRE(renderExt.width == expectedW);
            REQUIRE(renderExt.height == expectedH);
        }

        uint32_t capW = 0, capH = 0;
        std::vector<float> hdr;
        REQUIRE(ren->captureLinearHDR(*ctx, capW, capH, hdr));
        REQUIRE(capW == expectedW);
        REQUIRE(capH == expectedH);

        const ImageMetrics m = analyzeHDR(hdr);
        SPDLOG_INFO("GUI Scenario 3 Resize {}x{} (taau={}, internal={}x{}): meanLum={:.4f}, nonFinite={}, valErr={}",
                    capW, capH, expectUpscaled ? "0.67x" : "off",
                    renderExt.width, renderExt.height,
                    m.meanLum, m.nonFinite, ctx->getValidationErrorCount());
        REQUIRE(m.nonFinite == 0u);
        REQUIRE(m.meanLum > 0.02f);
        REQUIRE(ctx->getValidationErrorCount() == 0u);
    };

    // Part A: Native resolution resize sequence + 0x0 minimize/restore
    verifySize(800u, 600u, false);
    verifySize(1600u, 500u, false);
    verifySize(500u, 800u, false);

    // Minimize 0x0: stepSingleFrame skips cleanly without rendering or crashing
    app.simulateFramebufferResize(0u, 0u);
    REQUIRE(ren->isMinimized());
    const uint64_t framesBeforeMin = app.getRenderedFrameCount();
    for (int i = 0; i < 3; ++i) {
        REQUIRE(app.stepSingleFrame(1.0f / 60.0f));
    }
    REQUIRE(app.getRenderedFrameCount() == framesBeforeMin);
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    // Restore 0x0 -> 1280x720
    verifySize(1280u, 720u, false);
    REQUIRE_FALSE(ren->isMinimized());

    // Part B: Repeat resize + minimize/restore with TAAU 0.67x upscaling active!
    app.setUpscalerConfig(UpscalerConfig{UpscalerBackend::BuiltinTAAU, 0.67f, 0.25f, true});
    stepFrames(app, 4);
    REQUIRE(ren->isUpscalerActive());

    verifySize(800u, 600u, true);
    verifySize(1600u, 500u, true);
    verifySize(500u, 800u, true);

    app.simulateFramebufferResize(0u, 0u);
    REQUIRE(ren->isMinimized());
    const uint64_t framesBeforeMinTaau = app.getRenderedFrameCount();
    stepFrames(app, 2);
    REQUIRE(app.getRenderedFrameCount() == framesBeforeMinTaau);

    verifySize(1280u, 720u, true);
    REQUIRE_FALSE(ren->isMinimized());
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    app.shutdown();
}

// ============================================================================
// Scenario 4: ImGui Mouse Capture Isolation
// ============================================================================

TEST_CASE("GUI Scenario 4: ImGui Mouse Capture Isolation & Drag Continuity Across Panels",
          "[gui][imgui][isolation]") {
    Application app;
    REQUIRE(app.initialize("GUI_Test_Isolation", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true));
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));
    app.getUI()->showStats(true);
    stepFrames(app, 4);

    Camera* cam        = app.getCamera();
    VulkanContext* ctx = app.getVulkanContext();

    ImGuiWindow* statsWin = ImGui::FindWindowByName("Stats");
    REQUIRE(statsWin != nullptr);
    const float statsCenterX = statsWin->Pos.x + statsWin->Size.x * 0.5f;
    const float statsCenterY = statsWin->Pos.y + statsWin->Size.y * 0.5f;

    // 1. Hover directly over open Stats panel -> WantCaptureMouse MUST block viewport orbiting & scroll
    app.simulateCursorPos(statsCenterX, statsCenterY);
    stepFrames(app, 2);
    REQUIRE(ImGui::GetIO().WantCaptureMouse);

    const glm::vec3 posLocked    = cam->getPosition();
    const glm::vec3 targetLocked = cam->getTarget();
    const float azLocked         = cam->getAzimuth();
    const float elLocked         = cam->getElevation();
    const float radLocked        = cam->getRadius();

    app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, GLFW_MOD_ALT);
    REQUIRE(app.getActiveDragMode() == ViewportDragMode::None);
    for (int i = 1; i <= 5; ++i) {
        app.simulateCursorPos(statsCenterX + i * 12.0, statsCenterY + i * 8.0);
        stepFrames(app, 1);
    }
    app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, GLFW_MOD_ALT);
    app.simulateScroll(+3.0);
    stepFrames(app, 1);

    REQUIRE(cam->getPosition() == posLocked);
    REQUIRE(cam->getTarget() == targetLocked);
    REQUIRE(cam->getAzimuth() == azLocked);
    REQUIRE(cam->getElevation() == elLocked);
    REQUIRE(cam->getRadius() == radLocked);

    // 2. Start drag in open viewport, sweep directly across Stats panel, release while STILL over Stats
    const double openX = 820.0;
    const double openY = 380.0;
    app.simulateCursorPos(openX, openY);
    stepFrames(app, 2);
    REQUIRE_FALSE(ImGui::GetIO().WantCaptureMouse);

    app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, GLFW_MOD_ALT);
    REQUIRE(app.getActiveDragMode() == ViewportDragMode::Tumble);

    // Sweep smoothly from open viewport right into the Stats window
    float prevAz = cam->getAzimuth();
    for (int i = 1; i <= 6; ++i) {
        const double t = static_cast<double>(i) / 6.0;
        const double x = openX + (statsCenterX - openX) * t;
        const double y = openY + (statsCenterY - openY) * t;
        app.simulateCursorPos(x, y);
        stepFrames(app, 1);
        // Dragging left (-X) must keep increasing azimuth smoothly even while passing over Stats
        REQUIRE(cam->getAzimuth() > prevAz);
        prevAz = cam->getAzimuth();
    }

    // Release LMB while hovering directly over Stats panel -> drag must terminate cleanly!
    app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, GLFW_MOD_ALT);
    REQUIRE(app.getActiveDragMode() == ViewportDragMode::None);
    REQUIRE_FALSE(app.isMouseDragging());

    // Subsequent cursor movement must NOT keep moving camera
    const float azAfterRelease = cam->getAzimuth();
    app.simulateCursorPos(openX, openY);
    stepFrames(app, 2);
    REQUIRE(cam->getAzimuth() == azAfterRelease);
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    app.shutdown();
}

// ============================================================================
// Scenario 5: Human Menu, Hotkeys (Ctrl+O / ImGuiFileDialog / File -> Exit) & Hot-Loading USD
// ============================================================================

TEST_CASE("GUI Scenario 5: Ctrl+O ImGuiFileDialog, Hot-Loading Scenes 01->04->06 & File -> Exit Menu",
          "[gui][menu][hotload]") {
    Application app;
    REQUIRE(app.initialize("GUI_Test_MenuHotload", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true));
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));
    stepFrames(app, 4);

    Renderer* ren      = app.getRenderer();
    VulkanContext* ctx = app.getVulkanContext();

    // 1. Trigger Ctrl+O -> verify File Loader window opens & Browse... opens ImGuiFileDialog
    REQUIRE_FALSE(app.getUI()->isFileLoaderVisible());
    app.simulateKey(GLFW_KEY_O, GLFW_PRESS, GLFW_MOD_CONTROL);
    app.simulateKey(GLFW_KEY_O, GLFW_RELEASE, GLFW_MOD_CONTROL);
    stepFrames(app, 2);
    REQUIRE(app.getUI()->isFileLoaderVisible());

    ImGuiWindow* loaderWin = ImGui::FindWindowByName("Open USD / MaterialX File");
    REQUIRE(loaderWin != nullptr);
    REQUIRE(loaderWin->Active);

    // Click "Browse..." button inside "Open USD / MaterialX File" to open ImGuiFileDialog
    bool igfdOpened = false;
    for (float dy : {56.0f, 62.0f, 68.0f, 50.0f}) {
        for (float dx : {105.0f, 92.0f, 118.0f}) {
            clickAt(app, loaderWin->Pos.x + dx, loaderWin->Pos.y + dy);
            if (IGFD::FileDialog::Instance()->IsOpened("ChooseUSDFile")) {
                igfdOpened = true;
                break;
            }
        }
        if (igfdOpened) break;
    }
    REQUIRE(igfdOpened);

    // Render 2 frames with live ImGuiFileDialog displayed, then close dialog & loader cleanly
    stepFrames(app, 2);
    IGFD::FileDialog::Instance()->Close();
    // Click Cancel button (bottom right of loader window)
    clickAt(app, loaderWin->Pos.x + loaderWin->Size.x - 50.0f, loaderWin->Pos.y + loaderWin->Size.y - 22.0f);
    stepFrames(app, 2);

    // 2. Live hot-reloading across 01 -> 04 -> 06 (+ invalid file containment)
    auto verifyLoadedRender = [&](const char* label) {
        stepFrames(app, 4);
        uint32_t w = 0, h = 0;
        std::vector<float> hdr;
        REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
        const ImageMetrics m = analyzeHDR(hdr);
        SPDLOG_INFO("GUI Scenario 5 HotLoad {}: meanLum={:.4f}, nonFinite={}", label, m.meanLum, m.nonFinite);
        REQUIRE(m.nonFinite == 0u);
        REQUIRE(m.meanLum > 0.01f);
        REQUIRE(ctx->getValidationErrorCount() == 0u);
    };

    verifyLoadedRender("Scene01");

    REQUIRE(app.loadScene(scenePath("04_usd_composition_instancing.usda").string()));
    REQUIRE(app.getScene()->getInstanceCount() >= 110u);
    verifyLoadedRender("Scene04");

    REQUIRE(app.loadScene(scenePath("06_curves_points_volumes.usda").string()));
    REQUIRE(app.getScene()->getVolumeCount() >= 1u);
    verifyLoadedRender("Scene06");

    // Nonexistent asset must fail gracefully without crashing subsequent renders
    REQUIRE_FALSE(app.loadScene("does_not_exist_scene_xyz.usda"));
    stepFrames(app, 2);
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    // 3. Trigger real File -> Exit menu click on Main Menu Bar
    REQUIRE(app.isRunning());
    REQUIRE(glfwWindowShouldClose(app.getWindow()) == GLFW_FALSE);

    ImGuiWindow* menuBar = ImGui::FindWindowByName("##MainMenuBar");
    REQUIRE(menuBar != nullptr);
    clickAt(app, menuBar->Pos.x + 18.0f, menuBar->Pos.y + menuBar->Size.y * 0.5f);

    // Dear ImGui v1.91.9+ names menu popups "<Label>###Menu_<depth>"
    ImGuiWindow* filePopup = ImGui::FindWindowByName("File###Menu_00");
    if (!filePopup) {
        filePopup = ImGui::FindWindowByName("##Menu_00");
    }
    REQUIRE(filePopup != nullptr);
    REQUIRE(filePopup->Active);

    // "Exit" is the bottom item in the File menu popup
    clickAt(app, filePopup->Pos.x + filePopup->Size.x * 0.5f,
            filePopup->Pos.y + filePopup->Size.y - 12.0f);

    REQUIRE_FALSE(app.isRunning());
    REQUIRE(glfwWindowShouldClose(app.getWindow()) == GLFW_TRUE);
    REQUIRE_FALSE(app.stepSingleFrame(1.0f / 60.0f));
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    app.shutdown();
}

// ============================================================================
// Scenario 6: Render Modes, Debug Views, Tonemapper & Hardware RT Switching
// ============================================================================

TEST_CASE("GUI Scenario 6: All 4 RenderModes, 9 DebugViews, 3 TonemapModes & Live Hardware RT Toggle",
          "[gui][modes][rt]") {
    Application app;
    REQUIRE(app.initialize("GUI_Test_Modes", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true));
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));
    stepFrames(app, 6);

    Renderer* ren      = app.getRenderer();
    VulkanContext* ctx = app.getVulkanContext();

    // 1. Cycle all 4 RenderModes + Wireframe restore semantics
    const RenderMode renderModes[] = {
        RenderMode::LumenGI,
        RenderMode::OpenPBR,
        RenderMode::Solid,
        RenderMode::Wireframe,
    };
    for (RenderMode mode : renderModes) {
        app.setRenderMode(mode);
        REQUIRE(ren->getRenderMode() == mode);
        stepFrames(app, 3);
        if (mode != RenderMode::Wireframe) {
            uint32_t w = 0, h = 0;
            std::vector<float> hdr;
            REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
            const ImageMetrics m = analyzeHDR(hdr);
            REQUIRE(m.nonFinite == 0u);
            REQUIRE(m.meanLum > 0.01f);
        }
        REQUIRE(ctx->getValidationErrorCount() == 0u);
    }

    // Wireframe toggle off restores prior non-wireframe mode (Solid)
    app.setWireframeMode(false);
    REQUIRE(ren->getRenderMode() == RenderMode::Solid);
    app.setRenderMode(RenderMode::LumenGI);
    stepFrames(app, 4);

    // 2. Cycle all 9 DebugViews
    const DebugView debugViews[] = {
        DebugView::Final,
        DebugView::Albedo,
        DebugView::Normals,
        DebugView::RoughnessMetallic,
        DebugView::DirectLighting,
        DebugView::IndirectGI,
        DebugView::Reflections,
        DebugView::SurfaceCache,
        DebugView::MotionVectors,
    };
    for (DebugView view : debugViews) {
        app.setDebugView(view);
        REQUIRE(ren->getDebugView() == view);
        stepFrames(app, 2);
        uint32_t w = 0, h = 0;
        std::vector<float> hdr;
        REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
        REQUIRE(analyzeHDR(hdr).nonFinite == 0u);
        REQUIRE(ctx->getValidationErrorCount() == 0u);
    }
    app.setDebugView(DebugView::Final);
    stepFrames(app, 6);

    // 3. Cycle all 3 TonemapModes and verify measurably distinct RGBA8 outputs
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> imgACES, imgAgX, imgNone;

    app.setTonemapMode(TonemapMode::ACES);
    REQUIRE(ren->getTonemapMode() == TonemapMode::ACES);
    stepFrames(app, 2);
    REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgACES));

    app.setTonemapMode(TonemapMode::AgX);
    REQUIRE(ren->getTonemapMode() == TonemapMode::AgX);
    stepFrames(app, 2);
    REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgAgX));

    app.setTonemapMode(TonemapMode::None);
    REQUIRE(ren->getTonemapMode() == TonemapMode::None);
    stepFrames(app, 2);
    REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgNone));

    const float diffAcesAgx  = meanAbsDiffRGBA8(imgACES, imgAgX);
    const float diffAcesNone = meanAbsDiffRGBA8(imgACES, imgNone);
    const float diffAgxNone  = meanAbsDiffRGBA8(imgAgX, imgNone);
    SPDLOG_INFO("GUI Scenario 6 Tonemap diffs: ACES-AgX={:.4f}, ACES-None={:.4f}, AgX-None={:.4f}",
                diffAcesAgx, diffAcesNone, diffAgxNone);
    REQUIRE(diffAcesAgx > 0.005f);
    REQUIRE(diffAcesNone > 0.01f);
    REQUIRE(diffAgxNone > 0.01f);
    app.setTonemapMode(TonemapMode::ACES);

    // 4. Live Hardware RT toggle ON -> OFF -> ON
    const bool hwRtSupported = ctx->supportsRayTracing();
    if (hwRtSupported) {
        REQUIRE(ren->isRayTracingActive());
    }

    app.setForceDisableRT(true);
    stepFrames(app, 4);
    REQUIRE_FALSE(ren->isRayTracingActive());
    {
        std::vector<float> hdr;
        REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
        const ImageMetrics m = analyzeHDR(hdr);
        REQUIRE(m.nonFinite == 0u);
        REQUIRE(m.meanLum > 0.02f);
    }

    app.setForceDisableRT(false);
    stepFrames(app, 4);
    if (hwRtSupported) {
        REQUIRE(ren->isRayTracingActive());
    }
    {
        std::vector<float> hdr;
        REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
        const ImageMetrics m = analyzeHDR(hdr);
        REQUIRE(m.nonFinite == 0u);
        REQUIRE(m.meanLum > 0.02f);
    }

    REQUIRE(ctx->getValidationErrorCount() == 0u);
    app.shutdown();
}

// ============================================================================
// Scenario 7: Playback & Timeline Scrubbing (Scene 04 + walk_cycle.usda GPU Skinning)
// ============================================================================

TEST_CASE("GUI Scenario 7: Space Play/Pause, Speed, Timeline Scrubbing & GPU Skinning + BLAS Refit",
          "[gui][playback][skinning]") {
    Application app;
    REQUIRE(app.initialize("GUI_Test_Playback", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true));
    REQUIRE(app.loadScene(scenePath("04_usd_composition_instancing.usda").string()));
    stepFrames(app, 2, 1.0f / 24.0f);

    VulkanContext* ctx = app.getVulkanContext();
    Renderer* ren      = app.getRenderer();
    Scene* scene       = app.getScene();

    // 1. Space toggles play/pause (make sure cursor is in open viewport & ImGui does not capture keyboard)
    const bool playingInitially = app.isPlaying();
    app.simulateKey(GLFW_KEY_SPACE, GLFW_PRESS, 0);
    app.simulateKey(GLFW_KEY_SPACE, GLFW_RELEASE, 0);
    REQUIRE(app.isPlaying() == !playingInitially);

    app.simulateKey(GLFW_KEY_SPACE, GLFW_PRESS, 0);
    app.simulateKey(GLFW_KEY_SPACE, GLFW_RELEASE, 0);
    REQUIRE(app.isPlaying() == playingInitially);

    // 2. Speed adjustment & animated frame progression
    app.seekFrame(0.0f);
    REQUIRE_FALSE(app.isPlaying());
    const auto* spinnerT0 = scene->findMeshByPath("/World/OrbitRig/Arm/Spinner");
    REQUIRE(spinnerT0 != nullptr);
    const glm::vec3 posT0 = glm::vec3(spinnerT0->transform[3]);

    app.setPlaybackSpeed(2.0f);
    REQUIRE(app.getPlaybackSpeed() == Approx(2.0f));
    app.setPlaying(true);
    stepFrames(app, 6, 1.0f / 24.0f); // 6 steps * 2.0x = ~12 frames
    REQUIRE(scene->getCurrentTimeCode() == Approx(12.0).margin(0.5));

    // 3. Scrub to frame 60 + Right/Left single-frame stepping
    app.seekFrame(60.0f);
    stepFrames(app, 2, 1.0f / 24.0f);
    REQUIRE_FALSE(app.isPlaying());
    REQUIRE(scene->getCurrentTimeCode() == Approx(60.0).margin(0.1));

    const auto* spinnerT60 = scene->findMeshByPath("/World/OrbitRig/Arm/Spinner");
    REQUIRE(spinnerT60 != nullptr);
    const glm::vec3 posT60 = glm::vec3(spinnerT60->transform[3]);
    // At t=0: OrbitRig(-2,0.5,-2.5) + Arm(+1.5,0.5,0) => x=-0.5;
    // at t=60: OrbitRig(+2,0.5,-2.5) + rotY(180)*Arm(+1.5,0.5,0) => x=+0.5 (delta = 1.0 m)
    REQUIRE(glm::length(posT60 - posT0) == Approx(1.0f).margin(1e-2f));

    app.simulateKey(GLFW_KEY_RIGHT, GLFW_PRESS, 0);
    app.simulateKey(GLFW_KEY_RIGHT, GLFW_RELEASE, 0);
    REQUIRE(scene->getCurrentTimeCode() == Approx(61.0).margin(0.1));

    app.simulateKey(GLFW_KEY_LEFT, GLFW_PRESS, 0);
    app.simulateKey(GLFW_KEY_LEFT, GLFW_RELEASE, 0);
    REQUIRE(scene->getCurrentTimeCode() == Approx(60.0).margin(0.1));

    // 4. Scrub animated walk_cycle.usda with GPU Compute Skinning + In-Place BLAS Refit ON
    app.setGpuSkinningEnabled(true);
    REQUIRE(app.loadScene(dataPath("walk_cycle.usda").string()));
    REQUIRE(scene->getSkeletonCount() >= 1u);
    REQUIRE_FALSE(scene->getGpuSkinnedMeshes().empty());

    std::vector<glm::vec3> jointSamplePositions;
    for (float frame : {0.0f, 6.0f, 12.0f, 18.0f, 24.0f}) {
        app.seekFrame(frame);
        stepFrames(app, 3, 1.0f / 24.0f);

        const auto& inspectors = scene->getSkeletonInspectors();
        REQUIRE_FALSE(inspectors.empty());
        REQUIRE(inspectors[0].animatedWorldTransforms.size() == inspectors[0].jointCount);
        const size_t trackJoint = std::min<size_t>(5u, inspectors[0].animatedWorldTransforms.size() - 1u);
        jointSamplePositions.push_back(glm::vec3(inspectors[0].animatedWorldTransforms[trackJoint][3]));

        uint32_t w = 0, h = 0;
        std::vector<float> hdr;
        REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
        const ImageMetrics m = analyzeHDR(hdr);
        REQUIRE(m.nonFinite == 0u);
        REQUIRE(m.meanLum > 0.005f);
        REQUIRE(ctx->getValidationErrorCount() == 0u);
    }

    // Verify skeleton actually moved across scrubbed walk frames
    float maxJointDisp = 0.0f;
    for (size_t i = 1; i < jointSamplePositions.size(); ++i) {
        maxJointDisp = std::max(maxJointDisp, glm::length(jointSamplePositions[i] - jointSamplePositions[0]));
    }
    REQUIRE(maxJointDisp > 0.02f);
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    app.shutdown();
}

// ============================================================================
// Scenario 8: USD VariantSet & Authored Camera Switching
// ============================================================================

TEST_CASE("GUI Scenario 8: Live USD VariantSet (high<->low) & 3 Authored USD Cameras",
          "[gui][variants][cameras]") {
    Application app;
    REQUIRE(app.initialize("GUI_Test_VariantsCams", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true));

    VulkanContext* ctx = app.getVulkanContext();
    Renderer* ren      = app.getRenderer();
    Scene* scene       = app.getScene();

    // Part A: Live lodVariant switching on Scene 04 (04_usd_composition_instancing.usda)
    REQUIRE(app.loadScene(scenePath("04_usd_composition_instancing.usda").string()));
    stepFrames(app, 4);

    const auto& variantSets = scene->getVariantSets();
    REQUIRE_FALSE(variantSets.empty());

    const size_t highTris = totalSceneTriangles(*scene);
    const uint64_t revBefore = scene->getGeometryRevision();

    REQUIRE(scene->setVariantSelection("/World/ReferencedHero", "lodVariant", "low"));
    REQUIRE(scene->getGeometryRevision() > revBefore);
    const size_t lowTris = totalSceneTriangles(*scene);
    SPDLOG_INFO("GUI Scenario 8 VariantSet lodVariant: high={} tris -> low={} tris", highTris, lowTris);
    REQUIRE(lowTris < highTris);

    stepFrames(app, 4);
    {
        uint32_t w = 0, h = 0;
        std::vector<float> hdr;
        REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
        const ImageMetrics m = analyzeHDR(hdr);
        REQUIRE(m.nonFinite == 0u);
        REQUIRE(m.meanLum > 0.01f);
    }

    // Switch back to high -> exact triangle count restored
    REQUIRE(scene->setVariantSelection("/World/ReferencedHero", "lodVariant", "high"));
    REQUIRE(totalSceneTriangles(*scene) == highTris);
    stepFrames(app, 4);
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    // Part B: Cycle all 3 authored UsdGeomCameras on Scene 05 (05_lumen_gi_alcove_corridor.usda)
    REQUIRE(app.loadScene(scenePath("05_lumen_gi_alcove_corridor.usda").string()));
    REQUIRE(scene->getCameraCount() == 3u);

    std::vector<std::vector<uint8_t>> camImages(3);
    for (int i = 0; i < 3; ++i) {
        REQUIRE(app.selectSceneCamera(i));
        const glm::vec3 expectedPos = scene->getCameras()[static_cast<size_t>(i)].position;
        REQUIRE(app.getCamera()->getPosition().x == Approx(expectedPos.x).margin(1e-3f));
        REQUIRE(app.getCamera()->getPosition().y == Approx(expectedPos.y).margin(1e-3f));
        REQUIRE(app.getCamera()->getPosition().z == Approx(expectedPos.z).margin(1e-3f));

        stepFrames(app, 6);
        uint32_t w = 0, h = 0;
        std::vector<float> hdr;
        REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
        REQUIRE(analyzeHDR(hdr).nonFinite == 0u);
        REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, camImages[static_cast<size_t>(i)]));
        REQUIRE(ctx->getValidationErrorCount() == 0u);
    }

    // All 3 cameras must frame distinct views
    REQUIRE(meanAbsDiffRGBA8(camImages[0], camImages[1]) > 0.01f);
    REQUIRE(meanAbsDiffRGBA8(camImages[1], camImages[2]) > 0.01f);

    app.shutdown();
}

// ============================================================================
// Scenario 9: Scene Outliner Visibility, Skeleton Inspector, GPU Profiler & Shader Hot-Reload
// ============================================================================

TEST_CASE("GUI Scenario 9: Outliner Visibility Pixel Delta, Skeleton Inspector, GPU Profiler & Shader Hot-Reload",
          "[gui][outliner][profiler][hotreload]") {
    Application app;
    REQUIRE(app.initialize("GUI_Test_Wave2UI", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true));
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));

    VulkanContext* ctx = app.getVulkanContext();
    Renderer* ren      = app.getRenderer();
    Scene* scene       = app.getScene();

    // Open Scene Outliner & GPU Profiler panels to exercise their ImGui draw paths
    app.getUI()->showSceneOutliner(true);
    app.getUI()->showGpuProfiler(true);
    stepFrames(app, 8);

    REQUIRE(app.getUI()->isSceneOutlinerVisible());
    REQUIRE(app.getUI()->isGpuProfilerVisible());
    REQUIRE(ImGui::FindWindowByName("Scene Outliner") != nullptr);
    REQUIRE(ImGui::FindWindowByName("GPU Profiler & Telemetry") != nullptr);

    // 1. Scene Outliner visibility toggle: hide TallBox -> verify live pixel change -> restore TallBox
    const std::string tallBoxPath = "/World/Geometry/TallBox";
    REQUIRE(scene->isPrimVisible(tallBoxPath));

    uint32_t w = 0, h = 0;
    std::vector<float> hdrVisible;
    REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdrVisible));

    REQUIRE(scene->setPrimVisible(tallBoxPath, false));
    REQUIRE_FALSE(scene->isPrimVisible(tallBoxPath));
    ren->resetTemporalHistory();
    stepFrames(app, 6);

    std::vector<float> hdrHidden;
    REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdrHidden));
    const float visDelta = meanAbsDiffHDR(hdrVisible, hdrHidden);
    SPDLOG_INFO("GUI Scenario 9 Outliner hide '{}' meanAbsDiffHDR = {:.5f}", tallBoxPath, visDelta);
    REQUIRE(visDelta > 0.015f);

    REQUIRE(scene->setPrimVisible(tallBoxPath, true));
    REQUIRE(scene->isPrimVisible(tallBoxPath));
    ren->resetTemporalHistory();
    stepFrames(app, 6);

    // 2. GPU Timestamp Profiler telemetry verification
    REQUIRE(ren->isGpuProfilerSupported());
    REQUIRE(ren->getTotalGpuMs() > 0.0);
    REQUIRE_FALSE(ren->getGpuPassTimings().empty());
    bool hasNonZeroPass = false;
    for (const auto& timing : ren->getGpuPassTimings()) {
        REQUIRE(std::isfinite(timing.durationMs));
        REQUIRE(timing.durationMs >= 0.0);
        if (timing.durationMs > 0.0) {
            hasNonZeroPass = true;
        }
    }
    REQUIRE(hasNonZeroPass);
    SPDLOG_INFO("GUI Scenario 9 GPU Profiler: totalGpuMs={:.3f} ms across {} passes",
                ren->getTotalGpuMs(), ren->getGpuPassTimings().size());

    // 3. Shader Hot-Reload Watcher (using isolated temp copy so src/shaders/ stays 100% untouched!)
    {
        namespace fs = std::filesystem;
        const fs::path tempShaderDir =
            fs::temp_directory_path() / "usd_vk_gui_test_hot_reload_shaders";
        ScopedTempDir tempGuard(tempShaderDir);

        std::error_code ec;
        fs::copy(fs::path(TEST_SHADER_SOURCE_DIR),
                 tempShaderDir,
                 fs::copy_options::recursive | fs::copy_options::overwrite_existing,
                 ec);
        REQUIRE_FALSE(ec);

        const fs::path watchedFrag = tempShaderDir / "tonemap.frag";
        REQUIRE(fs::exists(watchedFrag));

        std::string originalSource;
        {
            std::ifstream ifs(watchedFrag, std::ios::binary);
            REQUIRE(ifs.is_open());
            std::ostringstream ss;
            ss << ifs.rdbuf();
            originalSource = ss.str();
        }
        REQUIRE_FALSE(originalSource.empty());

        ren->setShaderWatchDirectory(tempShaderDir);
        app.setShaderHotReloadEnabled(true);
        stepFrames(app, 2); // seeds initial write-time snapshot
        const uint32_t baseReloads = ren->getShaderReloadCount();

        // 3a. Valid touch (advance mtime by +2s) -> watcher automatically detects & reloads cleanly
        std::this_thread::sleep_for(std::chrono::milliseconds(280));
        const auto origTime = fs::last_write_time(watchedFrag);
        fs::last_write_time(watchedFrag, origTime + std::chrono::seconds(2));
        stepFrames(app, 2);

        REQUIRE(ren->getShaderReloadCount() == baseReloads + 1u);
        REQUIRE(ren->getLastShaderReloadStatus().rfind("Reloaded OK", 0) == 0);

        // 3b. Temporary invalid-GLSL edit -> watcher catches compile error & preserves working pipelines!
        std::this_thread::sleep_for(std::chrono::milliseconds(280));
        {
            std::ofstream ofs(watchedFrag, std::ios::binary | std::ios::trunc);
            ofs << originalSource << "\nTHIS_IS_INTENTIONALLY_INVALID_GLSL_SYNTAX(@@@);\n";
        }
        fs::last_write_time(watchedFrag, origTime + std::chrono::seconds(4));
        stepFrames(app, 2);

        REQUIRE(ren->getShaderReloadCount() == baseReloads + 1u);
        REQUIRE(ren->getLastShaderReloadStatus().rfind("Error:", 0) == 0);
        {
            std::vector<float> hdr;
            REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
            const ImageMetrics m = analyzeHDR(hdr);
            REQUIRE(m.nonFinite == 0u);
            REQUIRE(m.meanLum > 0.02f);
        }

        // 3c. Restore valid GLSL -> watcher recovers cleanly & reloads again!
        std::this_thread::sleep_for(std::chrono::milliseconds(280));
        {
            std::ofstream ofs(watchedFrag, std::ios::binary | std::ios::trunc);
            ofs << originalSource;
        }
        fs::last_write_time(watchedFrag, origTime + std::chrono::seconds(6));
        stepFrames(app, 2);

        REQUIRE(ren->getShaderReloadCount() == baseReloads + 2u);
        REQUIRE(ren->getLastShaderReloadStatus().rfind("Reloaded OK", 0) == 0);

        app.setShaderHotReloadEnabled(false);
        REQUIRE(ctx->getValidationErrorCount() == 0u);
    }

    // 4. Skeleton Inspector on walk_cycle.usda
    REQUIRE(app.loadScene(dataPath("walk_cycle.usda").string()));
    app.getUI()->showSkeletonInspector(true);
    stepFrames(app, 4);

    REQUIRE(app.getUI()->isSkeletonInspectorVisible());
    REQUIRE(ImGui::FindWindowByName("Skeleton Inspector") != nullptr);

    const auto& skels = scene->getSkeletonInspectors();
    REQUIRE_FALSE(skels.empty());
    REQUIRE(skels[0].jointCount >= 10u);
    REQUIRE(skels[0].jointNames.size() == skels[0].jointCount);
    REQUIRE(skels[0].jointParents.size() == skels[0].jointCount);
    REQUIRE(skels[0].animatedWorldTransforms.size() == skels[0].jointCount);
    for (const auto& mat : skels[0].animatedWorldTransforms) {
        for (int c = 0; c < 4; ++c) {
            for (int r = 0; r < 4; ++r) {
                REQUIRE(std::isfinite(mat[c][r]));
            }
        }
    }

    REQUIRE(ctx->getValidationErrorCount() == 0u);
    app.shutdown();
}

// ============================================================================
// Scenario 10: CLI Flag Parser Coverage & Clean Headless Teardown (Zero Stray Files)
// ============================================================================

TEST_CASE("GUI Scenario 10: CLI Flag Parser Coverage & Clean Headless Teardown",
          "[gui][cli][teardown]") {
    namespace fs = std::filesystem;

    // 1. Exhaustive CLI flag parser coverage
    SECTION("All supported flags parse into expected CliOptions") {
        const char* argv[] = {
            "usd_vulkan_engine",
            "--render-mode", "openpbr",
            "--debug-view", "normals",
            "--tonemap", "agx",
            "--upscaler", "taau",
            "--upscale-scale", "0.67",
            "--gpu-skinning",
            "--no-gpu-culling",
            "--mtlx-live-shaders",
            "--async-compute",
            "--mt-recording",
            "--shader-hot-reload",
            "--no-rt",
            "--camera", "2",
            "--exposure", "1.75",
            "--start-frame", "12.5",
            "--pause",
            "--headless",
            "--frames", "16",
            "--width", "800",
            "--height", "600",
            "--no-validation",
            "--screenshot", "out.png",
            "--exr-out", "out.exr",
            "data/scenes/01_cornell_box_gi.usda",
        };
        CliOptions opts;
        std::string err;
        REQUIRE(usd_vk::parseCommandLineArgs(static_cast<int>(std::size(argv)), argv, opts, &err));
        REQUIRE(err.empty());
        REQUIRE_FALSE(opts.showHelp);
        REQUIRE(opts.renderMode == RenderMode::OpenPBR);
        REQUIRE(opts.debugView == DebugView::Normals);
        REQUIRE(opts.tonemapMode == TonemapMode::AgX);
        REQUIRE(opts.upscalerConfig.backend == UpscalerBackend::BuiltinTAAU);
        REQUIRE(opts.upscalerConfig.renderScale == Approx(0.67f));
        REQUIRE(opts.gpuSkinning);
        REQUIRE(opts.disableGpuCulling);
        REQUIRE(opts.mtlxLiveShaders);
        REQUIRE(opts.asyncCompute);
        REQUIRE(opts.mtRecording);
        REQUIRE(opts.shaderHotReload);
        REQUIRE(opts.forceDisableRT);
        REQUIRE(opts.cameraIndex == 2);
        REQUIRE(opts.exposure == Approx(1.75f));
        REQUIRE(opts.startFrame == Approx(12.5f));
        REQUIRE(opts.pauseAnimation);
        REQUIRE(opts.headless);
        REQUIRE(opts.framesExplicitlySet);
        REQUIRE(opts.maxFrames == 16u);
        REQUIRE(opts.width == 800);
        REQUIRE(opts.height == 600);
        REQUIRE_FALSE(opts.enableValidation);
        REQUIRE(opts.screenshotPath == fs::path("out.png"));
        REQUIRE(opts.exrOutPath == fs::path("out.exr"));
        REQUIRE(opts.assetPath == "data/scenes/01_cornell_box_gi.usda");
    }

    SECTION("Aliases, --help, --wireframe & headless screenshot default 24 frames") {
        {
            const char* argv[] = {"usd_vulkan_engine", "--help"};
            CliOptions opts;
            std::string err;
            REQUIRE(usd_vk::parseCommandLineArgs(2, argv, opts, &err));
            REQUIRE(opts.showHelp);
        }
        {
            const char* argv[] = {
                "usd_vulkan_engine", "--headless", "--wireframe", "--screenshot", "cap.png"
            };
            CliOptions opts;
            std::string err;
            REQUIRE(usd_vk::parseCommandLineArgs(5, argv, opts, &err));
            REQUIRE(opts.renderMode == RenderMode::Wireframe);
            REQUIRE(opts.maxFrames == 24u);
        }
        {
            const char* argv[] = {
                "usd_vulkan_engine", "--render-mode", "solid", "--debug-view", "surface_cache",
                "--tonemap", "none", "--upscaler", "none"
            };
            CliOptions opts;
            std::string err;
            REQUIRE(usd_vk::parseCommandLineArgs(9, argv, opts, &err));
            REQUIRE(opts.renderMode == RenderMode::Solid);
            REQUIRE(opts.debugView == DebugView::SurfaceCache);
            REQUIRE(opts.tonemapMode == TonemapMode::None);
            REQUIRE(opts.upscalerConfig.backend == UpscalerBackend::None);
        }
    }

    SECTION("Invalid CLI values & missing arguments are rejected cleanly") {
        const std::vector<std::vector<const char*>> badInvocations = {
            {"usd_vulkan_engine", "--unknown-flag"},
            {"usd_vulkan_engine", "--width"},
            {"usd_vulkan_engine", "--width", "0"},
            {"usd_vulkan_engine", "--height", "-10"},
            {"usd_vulkan_engine", "--frames", "-1"},
            {"usd_vulkan_engine", "--render-mode", "bogus"},
            {"usd_vulkan_engine", "--debug-view", "bogus"},
            {"usd_vulkan_engine", "--tonemap", "bogus"},
            {"usd_vulkan_engine", "--upscaler", "bogus"},
            {"usd_vulkan_engine", "--upscale-scale", "0.2"},
            {"usd_vulkan_engine", "--upscale-scale", "1.5"},
            {"usd_vulkan_engine", "--upscale-scale", "nan"},
            {"usd_vulkan_engine", "--camera", "-1"},
            {"usd_vulkan_engine", "--exposure", "0"},
            {"usd_vulkan_engine", "--exposure", "inf"},
            {"usd_vulkan_engine", "--exposure", "nan"},
            {"usd_vulkan_engine", "--start-frame", "nan"},
        };
        for (const auto& args : badInvocations) {
            CliOptions opts;
            std::string err;
            REQUIRE_FALSE(usd_vk::parseCommandLineArgs(
                static_cast<int>(args.size()), args.data(), opts, &err));
            REQUIRE_FALSE(err.empty());
        }
    }

    // 2. Apply parsed CLI flags to a real headless Application & verify 0 validation errors + 0 stray imgui.ini
    SECTION("Headless Application run with CLI flags leaves zero validation errors and zero stray imgui.ini") {
        const fs::path cwdIni  = fs::current_path() / "imgui.ini";
        const fs::path rootIni = fs::path(TEST_REPO_ROOT) / "imgui.ini";
        const bool hadCwdIni   = fs::exists(cwdIni);
        const bool hadRootIni  = fs::exists(rootIni);

        const std::string cornell = scenePath("01_cornell_box_gi.usda").string();
        const char* argv[] = {
            "usd_vulkan_engine",
            "--headless",
            "--width", "800",
            "--height", "600",
            "--frames", "4",
            "--render-mode", "lumen",
            "--debug-view", "final",
            "--tonemap", "agx",
            "--upscaler", "taau",
            "--upscale-scale", "0.67",
            "--exposure", "1.2",
            "--async-compute",
            "--mt-recording",
            cornell.c_str(),
        };
        CliOptions opts;
        std::string err;
        REQUIRE(usd_vk::parseCommandLineArgs(static_cast<int>(std::size(argv)), argv, opts, &err));

        Application app;
        app.setMaxFrames(opts.maxFrames);
        app.setRenderMode(opts.renderMode);
        app.setDebugView(opts.debugView);
        app.setTonemapMode(opts.tonemapMode);
        app.setExposure(opts.exposure);
        app.setUpscalerConfig(opts.upscalerConfig);
        app.setAsyncComputeEnabled(opts.asyncCompute);
        app.setMultithreadedRecording(opts.mtRecording);

        REQUIRE(app.initialize("GUI_Test_CLI_Run", opts.width, opts.height,
                               /*enableValidationLayers=*/true, opts.headless));
        REQUIRE(app.loadScene(opts.assetPath));
        app.run();

        REQUIRE(app.getRenderedFrameCount() == 4u);
        REQUIRE(app.getVulkanContext()->getValidationErrorCount() == 0u);
        app.shutdown();

        if (!hadCwdIni) {
            REQUIRE_FALSE(fs::exists(cwdIni));
        }
        if (!hadRootIni) {
            REQUIRE_FALSE(fs::exists(rootIni));
        }
    }
}
