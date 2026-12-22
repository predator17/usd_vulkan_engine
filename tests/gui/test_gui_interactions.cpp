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
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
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

bool hasDisplayEnvironment() {
    const char* disp = std::getenv("DISPLAY");
    const char* wayl = std::getenv("WAYLAND_DISPLAY");
    return (disp != nullptr && disp[0] != '\0') || (wayl != nullptr && wayl[0] != '\0');
}

#define INIT_APP_OR_SKIP(app, title, w, h, val, headless)                         \
    do {                                                                          \
        if (!hasDisplayEnvironment()) {                                           \
            SKIP("No X11/Wayland display available for GUI test");                \
        }                                                                         \
        REQUIRE((app).initialize((title), (w), (h), (val), (headless)));          \
    } while (0)

void clickAt(Application& app, float x, float y) {
    app.simulateCursorPos(static_cast<double>(x), static_cast<double>(y));
    app.stepSingleFrame(1.0f / 60.0f);
    app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    app.stepSingleFrame(1.0f / 60.0f);
    app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
    app.stepSingleFrame(1.0f / 60.0f);
}

std::set<ImGuiWindow*> collectActivePopups() {
    std::set<ImGuiWindow*> out;
    ImGuiContext* g = ImGui::GetCurrentContext();
    if (!g) return out;
    for (int i = 0; i < g->Windows.Size; ++i) {
        ImGuiWindow* w = g->Windows[i];
        if (w && w->Active && !w->Hidden && (w->Flags & ImGuiWindowFlags_Popup)) {
            out.insert(w);
        }
    }
    return out;
}

ImGuiWindow* findNewPopupWindow(const std::set<ImGuiWindow*>& before) {
    ImGuiContext* g = ImGui::GetCurrentContext();
    if (!g) return nullptr;
    for (int i = g->Windows.Size - 1; i >= 0; --i) {
        ImGuiWindow* w = g->Windows[i];
        if (w && w->Active && !w->Hidden && (w->Flags & ImGuiWindowFlags_Popup) && !before.contains(w)) {
            return w;
        }
    }
    return nullptr;
}

void closeAllMenus(Application& app) {
    // Click outside popups in open viewport space rather than pressing Escape
    // (Application::handleKey maps uncaptured Escape to requestShutdown).
    for (int i = 0; i < 3; ++i) {
        if (collectActivePopups().empty()) break;
        clickAt(app, 760.0f, 360.0f);
    }
    app.simulateCursorPos(760.0, 360.0);
    stepFrames(app, 1);
}

ImGuiID currentFrameHoveredId() {
    ImGuiContext* g = ImGui::GetCurrentContext();
    return g ? g->HoveredId : 0u;
}

// Deterministically locate an ImGui widget inside `win` by matching GImGui->HoveredId == targetId.
bool findWidgetPosById(Application& app,
                       ImGuiWindow* win,
                       ImGuiID targetId,
                       float& outX,
                       float& outY,
                       bool horizontalBar = false,
                       float fixedProbeX = -1.0f) {
    if (!win) return false;
    if (horizontalBar) {
        const float y = win->Pos.y + win->Size.y * 0.5f;
        const float xEnd = win->Pos.x + win->Size.x - 4.0f;
        for (float x = win->Pos.x + 8.0f; x <= xEnd; x += 12.0f) {
            app.simulateCursorPos(static_cast<double>(x), static_cast<double>(y));
            app.stepSingleFrame(1.0f / 60.0f);
            if (currentFrameHoveredId() == targetId) {
                outX = x;
                outY = y;
                return true;
            }
        }
        return false;
    }

    const float probeX = (fixedProbeX >= 0.0f)
                             ? fixedProbeX
                             : (win->Pos.x + std::min(48.0f, win->Size.x * 0.5f));
    const float yStart = win->Pos.y + 8.0f;
    const float yEnd   = win->Pos.y + win->Size.y - 4.0f;
    const float stepY  = std::max(8.0f, ImGui::GetTextLineHeight() * 0.75f);
    for (float y = yStart; y <= yEnd; y += stepY) {
        app.simulateCursorPos(static_cast<double>(probeX), static_cast<double>(y));
        app.stepSingleFrame(1.0f / 60.0f);
        if (currentFrameHoveredId() == targetId) {
            outX = probeX;
            outY = y;
            return true;
        }
    }
    return false;
}

bool clickWidgetById(Application& app,
                     ImGuiWindow* win,
                     ImGuiID targetId,
                     bool horizontalBar = false,
                     float fixedProbeX = -1.0f) {
    float x = 0.0f, y = 0.0f;
    if (!findWidgetPosById(app, win, targetId, x, y, horizontalBar, fixedProbeX)) {
        return false;
    }
    clickAt(app, x, y);
    return true;
}

// ImGui::BeginMenuBar() pushes "##MenuBar"; both BeginMenu() and MenuItem() push `label` then call Selectable("").
ImGuiID menuItemIdFromSeed(ImGuiID parentSeed, const char* label) {
    return ImHashStr("", 0, ImHashStr(label, 0, parentSeed));
}

ImGuiID menuBarItemId(ImGuiWindow* menuBar, const char* label) {
    const ImGuiID barSeed = ImHashStr("##MenuBar", 0, menuBar->ID);
    return menuItemIdFromSeed(barSeed, label);
}

ImGuiWindow* openMainMenu(Application& app, const char* menuLabel) {
    closeAllMenus(app);
    ImGuiWindow* menuBar = ImGui::FindWindowByName("##MainMenuBar");
    REQUIRE(menuBar != nullptr);
    const auto before = collectActivePopups();
    REQUIRE(clickWidgetById(app, menuBar, menuBarItemId(menuBar, menuLabel), /*horizontalBar=*/true));
    ImGuiWindow* popup = findNewPopupWindow(before);
    REQUIRE(popup != nullptr);
    REQUIRE(popup->Active);
    return popup;
}

ImGuiWindow* openSubMenuById(Application& app, ImGuiWindow* parentPopup, ImGuiID subMenuId) {
    REQUIRE(parentPopup != nullptr);
    const auto before = collectActivePopups();
    float x = 0.0f, y = 0.0f;
    REQUIRE(findWidgetPosById(app, parentPopup, subMenuId, x, y));
    // Hover over submenu entry to trigger Dear ImGui submenu popup cleanly
    app.simulateCursorPos(static_cast<double>(x), static_cast<double>(y));
    stepFrames(app, 3);
    ImGuiWindow* subPopup = findNewPopupWindow(before);
    if (!subPopup) {
        clickAt(app, x, y);
        stepFrames(app, 2);
        subPopup = findNewPopupWindow(before);
    }
    REQUIRE(subPopup != nullptr);
    REQUIRE(subPopup->Active);
    return subPopup;
}

void clickViewPanelCheckbox(Application& app, const char* label) {
    ImGuiWindow* viewPopup = openMainMenu(app, "View");
    REQUIRE(clickWidgetById(app, viewPopup, viewPopup->GetID(label)));
    closeAllMenus(app);
}

void clickViewSubMenuItem(Application& app, const char* subMenuLabel, const char* itemLabel) {
    ImGuiWindow* viewPopup = openMainMenu(app, "View");
    ImGuiWindow* subPopup  = openSubMenuById(app, viewPopup, menuItemIdFromSeed(viewPopup->ID, subMenuLabel));
    REQUIRE(clickWidgetById(app, subPopup, menuItemIdFromSeed(subPopup->ID, itemLabel)));
    stepFrames(app, 1);
    closeAllMenus(app);
}

// Compute exact Dear ImGui ID for a Scene Outliner node's child widget ("##vis" or "##node")
ImGuiID computeOutlinerItemId(ImGuiWindow* outlinerWin,
                              const std::vector<usd_vk::SceneHierarchyNode>& hier,
                              int32_t targetIdx,
                              const char* widgetLabel,
                              int& outDepth) {
    std::vector<int32_t> chain;
    int32_t cur = targetIdx;
    while (cur >= 0 && static_cast<size_t>(cur) < hier.size()) {
        chain.push_back(cur);
        cur = hier[static_cast<size_t>(cur)].parentIndex;
    }
    std::reverse(chain.begin(), chain.end());
    outDepth = static_cast<int>(chain.size()) - 1;

    ImGuiID seed = outlinerWin->ID;
    for (size_t i = 0; i < chain.size(); ++i) {
        const int32_t idx = chain[i];
        seed = ImHashData(&idx, sizeof(idx), seed);
        if (i + 1u < chain.size()) {
            seed = ImHashStr("##node", 0, seed);
        }
    }
    return ImHashStr(widgetLabel, 0, seed);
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
    INIT_APP_OR_SKIP(app, "GUI_Test_Tumble", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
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
    INIT_APP_OR_SKIP(app, "GUI_Test_TrackDolly", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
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

TEST_CASE("GUI Scenario 3: Live Viewport Resize & 0x0 Minimize/Restore (Native & TAAU 0.67x) with Zero VMA Leak",
          "[gui][resize][taau][vram]") {
    Application app;
    app.setIniPersistenceEnabled(false);
    // Use a real live mapped GLFW window so X11/Vulkan WSI performs genuine interactive swapchain resizes
    INIT_APP_OR_SKIP(app, "GUI_Test_Resize", 960, 540, /*validation=*/true, /*headless=*/false);
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));
    stepFrames(app, 4);

    Renderer* ren      = app.getRenderer();
    VulkanContext* ctx = app.getVulkanContext();
    Camera* cam        = app.getCamera();

    int initW = 960, initH = 540;
    glfwGetFramebufferSize(app.getWindow(), &initW, &initH);
    const uint32_t baseW = static_cast<uint32_t>(std::max(1, initW));
    const uint32_t baseH = static_cast<uint32_t>(std::max(1, initH));

    ctx->waitIdle();
    VmaTotalStatistics baseVma{};
    vmaCalculateStatistics(ctx->getVmaAllocator(), &baseVma);
    const uint32_t baseAllocCount   = baseVma.total.statistics.allocationCount;
    const VkDeviceSize baseAllocBytes = baseVma.total.statistics.allocationBytes;

    auto verifySize = [&](uint32_t reqW, uint32_t reqH, bool expectUpscaled) {
        app.simulateFramebufferResize(reqW, reqH);
        stepFrames(app, 4);

        int actFbW = 0, actFbH = 0;
        glfwGetFramebufferSize(app.getWindow(), &actFbW, &actFbH);
        REQUIRE(actFbW > 0);
        REQUIRE(actFbH > 0);
        const uint32_t expectedW = static_cast<uint32_t>(actFbW);
        const uint32_t expectedH = static_cast<uint32_t>(actFbH);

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

    // Part A: Native resolution resize sequence (WM-safe dimensions) + 0x0 minimize/restore
    verifySize(800u, 600u, false);
    verifySize(1152u, 480u, false);
    verifySize(500u, 700u, false);

    // Minimize 0x0: stepSingleFrame skips cleanly without rendering or crashing
    app.simulateFramebufferResize(0u, 0u);
    REQUIRE(ren->isMinimized());
    const uint64_t framesBeforeMin = app.getRenderedFrameCount();
    for (int i = 0; i < 3; ++i) {
        REQUIRE(app.stepSingleFrame(1.0f / 60.0f));
    }
    REQUIRE(app.getRenderedFrameCount() == framesBeforeMin);
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    // Restore 0x0 -> baseW x baseH
    verifySize(baseW, baseH, false);
    REQUIRE_FALSE(ren->isMinimized());

    // Part B: Repeat resize + minimize/restore with TAAU 0.67x upscaling active!
    app.setUpscalerConfig(UpscalerConfig{UpscalerBackend::BuiltinTAAU, 0.67f, 0.25f, true});
    stepFrames(app, 4);
    REQUIRE(ren->isUpscalerActive());

    verifySize(800u, 600u, true);
    verifySize(1152u, 480u, true);
    verifySize(500u, 700u, true);

    app.simulateFramebufferResize(0u, 0u);
    REQUIRE(ren->isMinimized());
    const uint64_t framesBeforeMinTaau = app.getRenderedFrameCount();
    stepFrames(app, 2);
    REQUIRE(app.getRenderedFrameCount() == framesBeforeMinTaau);

    // Return to native baseline and assert zero VMA VRAM leak!
    app.setUpscalerConfig(UpscalerConfig{UpscalerBackend::None, 1.0f, 0.25f, true});
    verifySize(baseW, baseH, false);
    REQUIRE_FALSE(ren->isMinimized());
    ctx->waitIdle();

    VmaTotalStatistics afterVma{};
    vmaCalculateStatistics(ctx->getVmaAllocator(), &afterVma);
    SPDLOG_INFO("GUI Scenario 3 VMA check: base={} allocs ({:.2f} MiB) -> after={} allocs ({:.2f} MiB)",
                baseAllocCount, baseAllocBytes / (1024.0 * 1024.0),
                afterVma.total.statistics.allocationCount,
                afterVma.total.statistics.allocationBytes / (1024.0 * 1024.0));
    REQUIRE(afterVma.total.statistics.allocationCount <= baseAllocCount);
    REQUIRE(afterVma.total.statistics.allocationBytes <= baseAllocBytes + 2ull * 1024ull * 1024ull);
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    app.shutdown();
}

// ============================================================================
// Scenario 4: ImGui Mouse Capture Isolation
// ============================================================================

TEST_CASE("GUI Scenario 4: ImGui Mouse Capture Isolation & Drag Continuity Across Panels",
          "[gui][imgui][isolation]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_Isolation", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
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
    INIT_APP_OR_SKIP(app, "GUI_Test_MenuHotload", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));
    stepFrames(app, 4);

    Renderer* ren      = app.getRenderer();
    VulkanContext* ctx = app.getVulkanContext();

    // 1. Trigger Ctrl+O -> verify File Loader window opens & ID-verified Browse... opens ImGuiFileDialog
    REQUIRE_FALSE(app.getUI()->isFileLoaderVisible());
    app.simulateKey(GLFW_KEY_O, GLFW_PRESS, GLFW_MOD_CONTROL);
    app.simulateKey(GLFW_KEY_O, GLFW_RELEASE, GLFW_MOD_CONTROL);
    stepFrames(app, 2);
    REQUIRE(app.getUI()->isFileLoaderVisible());

    ImGuiWindow* loaderWin = ImGui::FindWindowByName("Open USD / MaterialX File");
    REQUIRE(loaderWin != nullptr);
    REQUIRE(loaderWin->Active);

    // Click "Browse..." via exact ImGuiID match (zero hardcoded pixel guesses!)
    const float browseProbeX = loaderWin->Pos.x + ImGui::GetStyle().WindowPadding.x +
                               ImGui::CalcTextSize("File Path:").x + ImGui::GetStyle().ItemSpacing.x + 30.0f;
    REQUIRE(clickWidgetById(app, loaderWin, loaderWin->GetID("Browse..."), /*horizontalBar=*/false, browseProbeX));
    REQUIRE(IGFD::FileDialog::Instance()->IsOpened("ChooseUSDFile"));

    // Render 2 frames with live ImGuiFileDialog displayed, then click Cancel inside loader window
    // and verify BOTH the loader window and the IGFD singleton close cleanly!
    stepFrames(app, 2);
    IGFD::FileDialog::Instance()->Close();
    stepFrames(app, 1);
    const float cancelProbeX = loaderWin->Pos.x + loaderWin->Size.x - 50.0f;
    REQUIRE(clickWidgetById(app, loaderWin, loaderWin->GetID("Cancel"), /*horizontalBar=*/false, cancelProbeX));
    stepFrames(app, 2);
    REQUIRE_FALSE(app.getUI()->isFileLoaderVisible());
    REQUIRE_FALSE(IGFD::FileDialog::Instance()->IsOpened("ChooseUSDFile"));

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

    // 3. Trigger real File -> Exit menu click on Main Menu Bar via exact ImGuiID lookup
    REQUIRE(app.isRunning());
    REQUIRE(glfwWindowShouldClose(app.getWindow()) == GLFW_FALSE);

    ImGuiWindow* filePopup = openMainMenu(app, "File");
    REQUIRE(clickWidgetById(app, filePopup, menuItemIdFromSeed(filePopup->ID, "Exit")));

    REQUIRE_FALSE(app.isRunning());
    REQUIRE(glfwWindowShouldClose(app.getWindow()) == GLFW_TRUE);
    REQUIRE_FALSE(app.stepSingleFrame(1.0f / 60.0f));
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    app.shutdown();
}

// ============================================================================
// Scenario 6: Real ImGui Menu & Panel Driven Render Modes, Debug Views, Tonemapper & Hardware RT
// ============================================================================

TEST_CASE("GUI Scenario 6: Real ImGui Menus for 4 RenderModes, 9 DebugViews, 3 TonemapModes & Lumen GI Controls RT Toggle",
          "[gui][modes][rt][widgets]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_Modes", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));
    stepFrames(app, 6);

    Renderer* ren      = app.getRenderer();
    VulkanContext* ctx = app.getVulkanContext();

    // 1. Cycle all 4 RenderModes via REAL View -> Render Mode ImGui submenu clicks!
    const std::pair<const char*, RenderMode> renderModes[] = {
        {"Lumen GI (Hybrid RT)",   RenderMode::LumenGI},
        {"OpenPBR (Direct + Env)", RenderMode::OpenPBR},
        {"Solid",                  RenderMode::Solid},
        {"Wireframe",              RenderMode::Wireframe},
    };
    for (const auto& [label, mode] : renderModes) {
        clickViewSubMenuItem(app, "Render Mode", label);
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

    // Uncheck View -> Wireframe Mode checkbox -> restores prior non-wireframe mode (Solid)
    clickViewPanelCheckbox(app, "Wireframe Mode");
    REQUIRE(ren->getRenderMode() == RenderMode::Solid);
    clickViewSubMenuItem(app, "Render Mode", "Lumen GI (Hybrid RT)");
    REQUIRE(ren->getRenderMode() == RenderMode::LumenGI);
    stepFrames(app, 4);

    // 2. Cycle all 9 DebugViews via REAL View -> GI / Material Debug ImGui submenu clicks!
    const std::pair<const char*, DebugView> debugViews[] = {
        {"Final",                DebugView::Final},
        {"Albedo",               DebugView::Albedo},
        {"Normals",              DebugView::Normals},
        {"Roughness / Metallic", DebugView::RoughnessMetallic},
        {"Direct Lighting",      DebugView::DirectLighting},
        {"Indirect GI",          DebugView::IndirectGI},
        {"Reflections",          DebugView::Reflections},
        {"Surface Cache",        DebugView::SurfaceCache},
        {"Motion Vectors",       DebugView::MotionVectors},
    };
    for (const auto& [label, view] : debugViews) {
        clickViewSubMenuItem(app, "GI / Material Debug", label);
        REQUIRE(ren->getDebugView() == view);
        stepFrames(app, 2);
        uint32_t w = 0, h = 0;
        std::vector<float> hdr;
        REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
        REQUIRE(analyzeHDR(hdr).nonFinite == 0u);
        REQUIRE(ctx->getValidationErrorCount() == 0u);
    }
    clickViewSubMenuItem(app, "GI / Material Debug", "Final");
    stepFrames(app, 6);

    // 3. Cycle all 3 TonemapModes via REAL View -> Tonemapper ImGui submenu clicks!
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> imgACES, imgAgX, imgNone;

    clickViewSubMenuItem(app, "Tonemapper", "ACES Filmic");
    REQUIRE(ren->getTonemapMode() == TonemapMode::ACES);
    stepFrames(app, 2);
    REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgACES));

    clickViewSubMenuItem(app, "Tonemapper", "AgX");
    REQUIRE(ren->getTonemapMode() == TonemapMode::AgX);
    stepFrames(app, 2);
    REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgAgX));

    clickViewSubMenuItem(app, "Tonemapper", "None (Linear)");
    REQUIRE(ren->getTonemapMode() == TonemapMode::None);
    stepFrames(app, 2);
    REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgNone));

    const float diffAcesAgx  = meanAbsDiffRGBA8(imgACES, imgAgX);
    const float diffAcesNone = meanAbsDiffRGBA8(imgACES, imgNone);
    const float diffAgxNone  = meanAbsDiffRGBA8(imgAgX, imgNone);
    SPDLOG_INFO("GUI Scenario 6 Real-Menu Tonemap diffs: ACES-AgX={:.4f}, ACES-None={:.4f}, AgX-None={:.4f}",
                diffAcesAgx, diffAcesNone, diffAgxNone);
    REQUIRE(diffAcesAgx > 0.005f);
    REQUIRE(diffAcesNone > 0.01f);
    REQUIRE(diffAgxNone > 0.01f);
    clickViewSubMenuItem(app, "Tonemapper", "ACES Filmic");

    // 4. Open "Lumen GI Controls" via REAL View -> Lumen GI & Render Controls checkbox,
    //    then click the REAL "Hardware Ray Tracing" checkbox inside "Lumen GI Controls" to toggle RT OFF -> ON!
    const bool hwRtSupported = ctx->supportsRayTracing();
    if (hwRtSupported) {
        REQUIRE(ren->isRayTracingActive());
    }
    REQUIRE_FALSE(app.getUI()->isGIControlsVisible());
    clickViewPanelCheckbox(app, "Lumen GI & Render Controls");
    stepFrames(app, 2);
    REQUIRE(app.getUI()->isGIControlsVisible());

    ImGuiWindow* giWin = ImGui::FindWindowByName("Lumen GI Controls");
    REQUIRE(giWin != nullptr);
    REQUIRE(giWin->Active);

    if (hwRtSupported) {
        REQUIRE(clickWidgetById(app, giWin, giWin->GetID("Hardware Ray Tracing")));
        stepFrames(app, 4);
        REQUIRE_FALSE(ren->isRayTracingActive());
        {
            std::vector<float> hdr;
            REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
            const ImageMetrics m = analyzeHDR(hdr);
            REQUIRE(m.nonFinite == 0u);
            REQUIRE(m.meanLum > 0.02f);
        }

        REQUIRE(clickWidgetById(app, giWin, giWin->GetID("Hardware Ray Tracing")));
        stepFrames(app, 4);
        REQUIRE(ren->isRayTracingActive());
        {
            std::vector<float> hdr;
            REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
            const ImageMetrics m = analyzeHDR(hdr);
            REQUIRE(m.nonFinite == 0u);
            REQUIRE(m.meanLum > 0.02f);
        }
    }

    REQUIRE(ctx->getValidationErrorCount() == 0u);
    app.shutdown();
}

// ============================================================================
// Scenario 7: Real PlaybackControls Widgets (Play/Pause, >>/<<, ##FrameSlider Scrub) & GPU Skinning Checkbox
// ============================================================================

TEST_CASE("GUI Scenario 7: Real PlaybackControls Play/Pause, ##FrameSlider Scrub, Hotkeys & Skeleton GPU Skinning Checkbox",
          "[gui][playback][skinning][widgets]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_Playback", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
    REQUIRE(app.loadScene(scenePath("04_usd_composition_instancing.usda").string()));
    stepFrames(app, 2, 1.0f / 24.0f);

    VulkanContext* ctx = app.getVulkanContext();
    Renderer* ren      = app.getRenderer();
    Scene* scene       = app.getScene();

    ImGuiWindow* pbWin = ImGui::FindWindowByName("PlaybackControls");
    REQUIRE(pbWin != nullptr);
    REQUIRE(pbWin->Active);

    // 1. Click REAL Play/Pause button (">" / "||") inside PlaybackControls!
    const bool playingInitially = app.isPlaying();
    REQUIRE(clickWidgetById(app, pbWin, pbWin->GetID(playingInitially ? "||" : ">"), /*horizontalBar=*/true));
    REQUIRE(app.isPlaying() == !playingInitially);

    // Space key toggles play/pause back
    app.simulateCursorPos(760.0, 360.0);
    stepFrames(app, 1, 1.0f / 24.0f);
    app.simulateKey(GLFW_KEY_SPACE, GLFW_PRESS, 0);
    app.simulateKey(GLFW_KEY_SPACE, GLFW_RELEASE, 0);
    REQUIRE(app.isPlaying() == playingInitially);

    // Ensure paused at frame 0, then click Play button ">" and verify animated frame progression
    app.seekFrame(0.0);
    stepFrames(app, 2, 1.0f / 24.0f);
    REQUIRE_FALSE(app.isPlaying());
    const auto* spinnerT0 = scene->findMeshByPath("/World/OrbitRig/Arm/Spinner");
    REQUIRE(spinnerT0 != nullptr);
    const glm::vec3 posT0 = glm::vec3(spinnerT0->transform[3]);

    REQUIRE(clickWidgetById(app, pbWin, pbWin->GetID(">"), /*horizontalBar=*/true));
    REQUIRE(app.isPlaying());
    stepFrames(app, 6, 1.0f / 24.0f);
    REQUIRE(scene->getCurrentTimeCode() >= 5.0);
    REQUIRE(clickWidgetById(app, pbWin, pbWin->GetID("||"), /*horizontalBar=*/true));
    REQUIRE_FALSE(app.isPlaying());

    // 2. Drag the REAL ##FrameSlider widget in PlaybackControls to scrub to mid-timeline!
    const ImGuiID sliderId = pbWin->GetID("##FrameSlider");
    float sliderY = pbWin->Pos.y + pbWin->Size.y * 0.5f;
    float sliderMinX = 1e9f, sliderMaxX = -1e9f;
    for (float x = pbWin->Pos.x + 8.0f; x <= pbWin->Pos.x + pbWin->Size.x - 8.0f; x += 8.0f) {
        app.simulateCursorPos(static_cast<double>(x), static_cast<double>(sliderY));
        app.stepSingleFrame(1.0f / 24.0f);
        if (currentFrameHoveredId() == sliderId) {
            sliderMinX = std::min(sliderMinX, x);
            sliderMaxX = std::max(sliderMaxX, x);
        }
    }
    REQUIRE(sliderMaxX > sliderMinX + 40.0f);

    // Click & drag ##FrameSlider to ~50% (frame ~60 of 0..120)
    const float sliderMidX = 0.5f * (sliderMinX + sliderMaxX);
    app.simulateCursorPos(static_cast<double>(sliderMinX + 12.0f), static_cast<double>(sliderY));
    stepFrames(app, 1, 1.0f / 24.0f);
    app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    stepFrames(app, 1, 1.0f / 24.0f);
    app.simulateCursorPos(static_cast<double>(sliderMidX), static_cast<double>(sliderY));
    stepFrames(app, 2, 1.0f / 24.0f);
    app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
    stepFrames(app, 2, 1.0f / 24.0f);

    const double scrubbedFrame = scene->getCurrentTimeCode();
    SPDLOG_INFO("GUI Scenario 7 ##FrameSlider drag scrubbed timeline to frame {:.2f}", scrubbedFrame);
    REQUIRE(scrubbedFrame > 35.0);
    REQUIRE(scrubbedFrame < 85.0);

    // Verify exact transform at frame 60 + >> and << buttons in PlaybackControls + Right/Left keys
    app.seekFrame(60.0);
    stepFrames(app, 2, 1.0f / 24.0f);
    const auto* spinnerT60 = scene->findMeshByPath("/World/OrbitRig/Arm/Spinner");
    REQUIRE(spinnerT60 != nullptr);
    const glm::vec3 posT60 = glm::vec3(spinnerT60->transform[3]);
    REQUIRE(glm::length(posT60 - posT0) == Approx(1.0f).margin(1e-2f));

    REQUIRE(clickWidgetById(app, pbWin, pbWin->GetID(">>"), /*horizontalBar=*/true));
    REQUIRE(scene->getCurrentTimeCode() == Approx(61.0).margin(0.1));
    REQUIRE(clickWidgetById(app, pbWin, pbWin->GetID("<<"), /*horizontalBar=*/true));
    REQUIRE(scene->getCurrentTimeCode() == Approx(60.0).margin(0.1));

    app.simulateCursorPos(760.0, 360.0);
    stepFrames(app, 1, 1.0f / 24.0f);
    app.simulateKey(GLFW_KEY_RIGHT, GLFW_PRESS, 0);
    app.simulateKey(GLFW_KEY_RIGHT, GLFW_RELEASE, 0);
    REQUIRE(scene->getCurrentTimeCode() == Approx(61.0).margin(0.1));
    app.simulateKey(GLFW_KEY_LEFT, GLFW_PRESS, 0);
    app.simulateKey(GLFW_KEY_LEFT, GLFW_RELEASE, 0);
    REQUIRE(scene->getCurrentTimeCode() == Approx(60.0).margin(0.1));

    // 3. Open Skeleton Inspector via View menu checkbox & toggle REAL GPU Skinning checkbox on walk_cycle.usda
    REQUIRE(app.loadScene(dataPath("walk_cycle.usda").string()));
    REQUIRE(scene->getSkeletonCount() >= 1u);
    REQUIRE_FALSE(app.isGpuSkinningEnabled());

    clickViewPanelCheckbox(app, "Skeleton Inspector");
    stepFrames(app, 2, 1.0f / 24.0f);
    ImGuiWindow* skelWin = ImGui::FindWindowByName("Skeleton Inspector");
    REQUIRE(skelWin != nullptr);
    REQUIRE(skelWin->Active);
    REQUIRE(clickWidgetById(app, skelWin, skelWin->GetID("GPU Compute Skinning (+ In-Place BLAS Refit)")));
    stepFrames(app, 2, 1.0f / 24.0f);
    REQUIRE(app.isGpuSkinningEnabled());
    REQUIRE_FALSE(scene->getGpuSkinnedMeshes().empty());

    std::vector<glm::vec3> jointSamplePositions;
    for (double frame : {0.0, 6.0, 12.0, 18.0, 24.0}) {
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

    float maxJointDisp = 0.0f;
    for (size_t i = 1; i < jointSamplePositions.size(); ++i) {
        maxJointDisp = std::max(maxJointDisp, glm::length(jointSamplePositions[i] - jointSamplePositions[0]));
    }
    REQUIRE(maxJointDisp > 0.02f);
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    app.shutdown();
}

// ============================================================================
// Scenario 8: Real USD Variants Menu (UAF-Free), Scene Cameras Menu & P0 Exact UsdGeomCamera fovY + Roll Preservation
// ============================================================================

TEST_CASE("GUI Scenario 8: Real USD Variants Menu (Deferred UAF-Free), Scene Cameras Menu & P0 Exact UsdGeomCamera fovY/Roll",
          "[gui][variants][cameras][fovy][p0][widgets]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_VariantsCams", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);

    VulkanContext* ctx = app.getVulkanContext();
    Renderer* ren      = app.getRenderer();
    Scene* scene       = app.getScene();

    // Part A: Live lodVariant switching via REAL View -> USD Variants -> /World/ReferencedHero : lodVariant ImGui menu!
    // Exercises Wave-2 deferred callback dispatch (prevents iterator invalidation / UAF on setVariantSets()).
    REQUIRE(app.loadScene(scenePath("04_usd_composition_instancing.usda").string()));
    stepFrames(app, 4);

    const auto& variantSets = scene->getVariantSets();
    REQUIRE_FALSE(variantSets.empty());

    int heroLodIdx = -1;
    for (size_t i = 0; i < variantSets.size(); ++i) {
        if (variantSets[i].primPath == "/World/ReferencedHero" && variantSets[i].variantSetName == "lodVariant") {
            heroLodIdx = static_cast<int>(i);
            break;
        }
    }
    REQUIRE(heroLodIdx >= 0);
    const std::string heroLodLabel = "/World/ReferencedHero : lodVariant";

    auto selectVariantViaMenu = [&](const char* variantName) {
        ImGuiWindow* viewPopup = openMainMenu(app, "View");
        ImGuiWindow* variantsPopup = openSubMenuById(app, viewPopup, menuItemIdFromSeed(viewPopup->ID, "USD Variants"));
        const ImGuiID subMenuId = menuItemIdFromSeed(
            ImHashData(&heroLodIdx, sizeof(heroLodIdx), variantsPopup->ID),
            heroLodLabel.c_str());
        ImGuiWindow* lodPopup = openSubMenuById(app, variantsPopup, subMenuId);
        REQUIRE(clickWidgetById(app, lodPopup, menuItemIdFromSeed(lodPopup->ID, variantName)));
        stepFrames(app, 2);
        closeAllMenus(app);
    };

    const size_t highTris = totalSceneTriangles(*scene);
    const uint64_t revBefore = scene->getGeometryRevision();

    selectVariantViaMenu("low");
    REQUIRE(scene->getGeometryRevision() > revBefore);
    const size_t lowTris = totalSceneTriangles(*scene);
    SPDLOG_INFO("GUI Scenario 8 Real USD Variants Menu lodVariant: high={} tris -> low={} tris", highTris, lowTris);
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

    // Switch back to high via REAL menu -> exact triangle count restored
    selectVariantViaMenu("high");
    REQUIRE(totalSceneTriangles(*scene) == highTris);
    stepFrames(app, 4);
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    // Part B: Cycle all 3 authored UsdGeomCameras on Scene 05 via REAL View -> Scene Cameras ImGui menu!
    REQUIRE(app.loadScene(scenePath("05_lumen_gi_alcove_corridor.usda").string()));
    REQUIRE(scene->getCameraCount() == 3u);
    stepFrames(app, 2);

    std::vector<std::vector<uint8_t>> camImages(3);
    for (int i = 0; i < 3; ++i) {
        const auto& camInfo = scene->getCameras()[static_cast<size_t>(i)];
        const std::string menuLabel =
            "[" + std::to_string(i) + "] " + (camInfo.name.empty() ? camInfo.primPath : camInfo.name);
        clickViewSubMenuItem(app, "Scene Cameras", menuLabel.c_str());

        REQUIRE(app.getCamera()->getPosition().x == Approx(camInfo.position.x).margin(1e-3f));
        REQUIRE(app.getCamera()->getPosition().y == Approx(camInfo.position.y).margin(1e-3f));
        REQUIRE(app.getCamera()->getPosition().z == Approx(camInfo.position.z).margin(1e-3f));
        REQUIRE(ren->getCameraFovY() == Approx(camInfo.fovYDegrees).margin(0.05f));

        stepFrames(app, 6);
        uint32_t w = 0, h = 0;
        std::vector<float> hdr;
        REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
        REQUIRE(analyzeHDR(hdr).nonFinite == 0u);
        REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, camImages[static_cast<size_t>(i)]));
        REQUIRE(ctx->getValidationErrorCount() == 0u);
    }

    REQUIRE(meanAbsDiffRGBA8(camImages[0], camImages[1]) > 0.01f);
    REQUIRE(meanAbsDiffRGBA8(camImages[1], camImages[2]) > 0.01f);

    // Part C [P0]: Exact UsdGeomCamera fovY (landscape 36x24mm f=24.14mm -> 52.87 deg, portrait 20x36mm)
    //              AND subtle authored roll preservation until interactive Maya Tumble orbit!
    {
        namespace fs = std::filesystem;
        static std::atomic<uint64_t> camTmpCnt{0};
        const fs::path camDir = fs::temp_directory_path() /
            ("usd_vk_gui_p0_cam_fovy_" + std::to_string(++camTmpCnt));
        ScopedTempDir camGuard(camDir);
        const fs::path camUsda = camDir / "camera_fovy_roll.usda";
        {
            std::ofstream ofs(camUsda);
            ofs << R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def Mesh "CenterCube" {
        int[] faceVertexCounts = [4,4,4,4,4,4]
        int[] faceVertexIndices = [0,1,2,3, 4,5,6,7, 8,9,10,11, 12,13,14,15, 16,17,18,19, 20,21,22,23]
        point3f[] points = [(-0.5,-0.5,0.5),(0.5,-0.5,0.5),(0.5,0.5,0.5),(-0.5,0.5,0.5),
                            (0.5,-0.5,-0.5),(-0.5,-0.5,-0.5),(-0.5,0.5,-0.5),(0.5,0.5,-0.5),
                            (-0.5,0.5,0.5),(0.5,0.5,0.5),(0.5,0.5,-0.5),(-0.5,0.5,-0.5),
                            (-0.5,-0.5,-0.5),(0.5,-0.5,-0.5),(0.5,-0.5,0.5),(-0.5,-0.5,0.5),
                            (0.5,-0.5,0.5),(0.5,-0.5,-0.5),(0.5,0.5,-0.5),(0.5,0.5,0.5),
                            (-0.5,-0.5,-0.5),(-0.5,-0.5,0.5),(-0.5,0.5,0.5),(-0.5,0.5,-0.5)]
    }
    def Camera "LandscapeRolledCam" {
        float focalLength = 24.14
        float horizontalAperture = 36.0
        float verticalAperture = 24.0
        float2 clippingRange = (0.1, 500.0)
        double3 xformOp:translate = (0, 0.5, 4.0)
        float3 xformOp:rotateXYZ = (0, 0, 0.8)
        uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateXYZ"]
    }
    def Camera "PortraitCam" {
        float focalLength = 35.0
        float horizontalAperture = 20.0
        float verticalAperture = 36.0
        float2 clippingRange = (0.1, 500.0)
        double3 xformOp:translate = (0, 0.5, 5.0)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
}
)";
        }

        REQUIRE(app.loadScene(camUsda.string()));
        stepFrames(app, 2);
        REQUIRE(scene->getCameraCount() == 2u);

        const auto& landCam = scene->getCameras()[0];
        const auto& portCam = scene->getCameras()[1];
        const float expectedLandFovY = glm::degrees(2.0f * std::atan(24.0f / (2.0f * 24.14f))); // 52.87 deg
        const float expectedLandFovX = glm::degrees(2.0f * std::atan(36.0f / (2.0f * 24.14f))); // 73.40 deg
        const float expectedPortFovY = glm::degrees(2.0f * std::atan(36.0f / (2.0f * 35.0f)));  // 54.43 deg

        REQUIRE(landCam.fovYDegrees == Approx(expectedLandFovY).margin(0.05f));
        REQUIRE(landCam.fovXDegrees == Approx(expectedLandFovX).margin(0.05f));
        REQUIRE(portCam.fovYDegrees == Approx(expectedPortFovY).margin(0.05f));

        // Select LandscapeRolledCam via selectSceneCamera -> MUST set exact fovYDegrees (52.87 deg), NEVER fovXDegrees (73.40 deg)!
        REQUIRE(app.selectSceneCamera(0));
        REQUIRE(ren->getCameraFovY() == Approx(landCam.fovYDegrees).margin(0.05f));
        REQUIRE(std::abs(ren->getCameraFovY() - landCam.fovXDegrees) > 15.0f);

        // Subtle 0.8 deg authored roll MUST be preserved verbatim until Maya Tumble orbit!
        const float rollRad = glm::radians(0.8f);
        REQUIRE(app.getCamera()->getUp().x == Approx(-std::sin(rollRad)).margin(1e-3f));
        REQUIRE(app.getCamera()->getUp().y == Approx(std::cos(rollRad)).margin(1e-3f));

        // Interactive Maya Tumble orbit levels camera up back to world (0, 1, 0)
        performMultiStepDrag(app, GLFW_MOUSE_BUTTON_LEFT, GLFW_MOD_ALT,
                             760.0, 360.0, +40.0, 0.0, 3, ViewportDragMode::Tumble);
        REQUIRE(app.getCamera()->getUp().x == Approx(0.0f).margin(1e-4f));
        REQUIRE(app.getCamera()->getUp().y == Approx(1.0f).margin(1e-4f));
        REQUIRE(app.getCamera()->getUp().z == Approx(0.0f).margin(1e-4f));

        // Pressing Home restores the authored 0.8 deg camera roll cleanly
        app.simulateKey(GLFW_KEY_HOME, GLFW_PRESS, 0);
        app.simulateKey(GLFW_KEY_HOME, GLFW_RELEASE, 0);
        stepFrames(app, 2);
        REQUIRE(app.getCamera()->getUp().x == Approx(-std::sin(rollRad)).margin(1e-3f));

        // Select PortraitCam via REAL View -> Scene Cameras menu -> sets exact portrait fovYDegrees (54.43 deg)!
        clickViewSubMenuItem(app, "Scene Cameras", "[1] PortraitCam");
        REQUIRE(ren->getCameraFovY() == Approx(portCam.fovYDegrees).margin(0.05f));
        REQUIRE(ren->getCameraFovY() > portCam.fovXDegrees + 15.0f);
        REQUIRE(ctx->getValidationErrorCount() == 0u);
    }

    app.shutdown();
}

// ============================================================================
// Scenario 9: Real View Panel Checkboxes, Outliner ##vis Checkbox, Skeleton Inspector, GPU Profiler & Shader Hot-Reload
// ============================================================================

TEST_CASE("GUI Scenario 9: Real Outliner ##vis Checkbox, View Panel Checkboxes, GPU Profiler & Shader Hot-Reload",
          "[gui][outliner][profiler][hotreload][widgets]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_Wave2UI", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));

    VulkanContext* ctx = app.getVulkanContext();
    Renderer* ren      = app.getRenderer();
    Scene* scene       = app.getScene();

    // Open Scene Outliner & GPU Profiler via REAL View menu checkboxes (not raw C++ setters!)
    REQUIRE_FALSE(app.getUI()->isSceneOutlinerVisible());
    REQUIRE_FALSE(app.getUI()->isGpuProfilerVisible());
    clickViewPanelCheckbox(app, "Scene Outliner");
    clickViewPanelCheckbox(app, "GPU Profiler & Telemetry");
    stepFrames(app, 8);

    REQUIRE(app.getUI()->isSceneOutlinerVisible());
    REQUIRE(app.getUI()->isGpuProfilerVisible());
    ImGuiWindow* outlinerWin = ImGui::FindWindowByName("Scene Outliner");
    REQUIRE(outlinerWin != nullptr);
    REQUIRE(ImGui::FindWindowByName("GPU Profiler & Telemetry") != nullptr);

    // 1. Expand "Geometry" node & toggle TallBox visibility via REAL Scene Outliner ##vis checkbox!
    const std::string tallBoxPath = "/World/Geometry/TallBox";
    REQUIRE(scene->isPrimVisible(tallBoxPath));

    const auto& hierarchy = scene->getHierarchy();
    int32_t geomIdx = -1;
    int32_t tallBoxIdx = -1;
    for (size_t i = 0; i < hierarchy.size(); ++i) {
        if (hierarchy[i].primPath == "/World/Geometry") geomIdx = static_cast<int32_t>(i);
        if (hierarchy[i].primPath == tallBoxPath) tallBoxIdx = static_cast<int32_t>(i);
    }
    REQUIRE(geomIdx >= 0);
    REQUIRE(tallBoxIdx >= 0);

    // Expand /World/Geometry by clicking the tree node arrow (right after its ##vis checkbox)
    int geomDepth = 0;
    const ImGuiID geomNodeId = computeOutlinerItemId(outlinerWin, hierarchy, geomIdx, "##node", geomDepth);
    const ImGuiStyle& style = ImGui::GetStyle();
    const float frameH = ImGui::GetFrameHeight();
    const float geomArrowX = outlinerWin->Pos.x + style.WindowPadding.x +
                             static_cast<float>(geomDepth) * style.IndentSpacing +
                             frameH + style.ItemSpacing.x + frameH * 0.45f;
    REQUIRE(clickWidgetById(app, outlinerWin, geomNodeId, /*horizontalBar=*/false, geomArrowX));
    stepFrames(app, 2);

    uint32_t w = 0, h = 0;
    std::vector<float> hdrVisible;
    REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdrVisible));

    // Click TallBox's real ##vis checkbox inside Scene Outliner -> triggers deferred visibility callback!
    int boxDepth = 0;
    const ImGuiID boxVisId = computeOutlinerItemId(outlinerWin, hierarchy, tallBoxIdx, "##vis", boxDepth);
    const float boxVisX = outlinerWin->Pos.x + style.WindowPadding.x +
                          static_cast<float>(boxDepth) * style.IndentSpacing + frameH * 0.5f;
    REQUIRE(clickWidgetById(app, outlinerWin, boxVisId, /*horizontalBar=*/false, boxVisX));
    REQUIRE_FALSE(scene->isPrimVisible(tallBoxPath));
    ren->resetTemporalHistory();
    stepFrames(app, 6);

    std::vector<float> hdrHidden;
    REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdrHidden));
    const float visDelta = meanAbsDiffHDR(hdrVisible, hdrHidden);
    SPDLOG_INFO("GUI Scenario 9 Real Outliner ##vis hide '{}' meanAbsDiffHDR = {:.5f}", tallBoxPath, visDelta);
    REQUIRE(visDelta > 0.015f);

    // Click TallBox's ##vis checkbox again -> restores visibility to true!
    REQUIRE(clickWidgetById(app, outlinerWin, boxVisId, /*horizontalBar=*/false, boxVisX));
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

    // 3. Shader Hot-Reload Watcher (using isolated temp copy + forceImmediate poll -> fast & zero flaky sleeps!)
    {
        namespace fs = std::filesystem;
        static std::atomic<uint64_t> hotTmpCnt{0};
        const fs::path tempShaderDir =
            fs::temp_directory_path() / ("usd_vk_gui_test_hot_reload_shaders_" + std::to_string(++hotTmpCnt));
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

        // 3a. Valid touch (advance mtime by +2s) -> watcher detects & reloads cleanly
        const auto origTime = fs::last_write_time(watchedFrag);
        fs::last_write_time(watchedFrag, origTime + std::chrono::seconds(2));
        REQUIRE(ren->pollShaderHotReload(*ctx, /*forceImmediate=*/true));
        stepFrames(app, 2);

        REQUIRE(ren->getShaderReloadCount() == baseReloads + 1u);
        REQUIRE(ren->getLastShaderReloadStatus().rfind("Reloaded OK", 0) == 0);

        // 3b. Temporary invalid-GLSL edit -> watcher catches compile error & preserves working pipelines!
        {
            std::ofstream ofs(watchedFrag, std::ios::binary | std::ios::trunc);
            ofs << originalSource << "\nTHIS_IS_INTENTIONALLY_INVALID_GLSL_SYNTAX(@@@);\n";
        }
        fs::last_write_time(watchedFrag, origTime + std::chrono::seconds(4));
        REQUIRE_FALSE(ren->pollShaderHotReload(*ctx, /*forceImmediate=*/true));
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
        {
            std::ofstream ofs(watchedFrag, std::ios::binary | std::ios::trunc);
            ofs << originalSource;
        }
        fs::last_write_time(watchedFrag, origTime + std::chrono::seconds(6));
        REQUIRE(ren->pollShaderHotReload(*ctx, /*forceImmediate=*/true));
        stepFrames(app, 2);

        REQUIRE(ren->getShaderReloadCount() == baseReloads + 2u);
        REQUIRE(ren->getLastShaderReloadStatus().rfind("Reloaded OK", 0) == 0);

        app.setShaderHotReloadEnabled(false);
        REQUIRE(ctx->getValidationErrorCount() == 0u);
    }

    // 4. Skeleton Inspector opened via REAL View menu checkbox on walk_cycle.usda
    REQUIRE(app.loadScene(dataPath("walk_cycle.usda").string()));
    clickViewPanelCheckbox(app, "Skeleton Inspector");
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
            {"usd_vulkan_engine", "--width", "999999999999999999999"},
            {"usd_vulkan_engine", "--width", " 800"},
            {"usd_vulkan_engine", "--height", "-10"},
            {"usd_vulkan_engine", "--frames", "-1"},
            {"usd_vulkan_engine", "--frames", "999999999999999999999999"},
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
            {"usd_vulkan_engine", "--start-frame", "inf"},
            {"usd_vulkan_engine", "--screenshot", ""},
            {"usd_vulkan_engine", "--screenshot", "--pause"},
            {"usd_vulkan_engine", "--exr-out", ""},
            {"usd_vulkan_engine", "--exr-out", "--headless"},
            {"usd_vulkan_engine", "scene_a.usda", "scene_b.usda"},
        };
        for (const auto& args : badInvocations) {
            CliOptions opts;
            std::string err;
            REQUIRE_FALSE(usd_vk::parseCommandLineArgs(
                static_cast<int>(args.size()), args.data(), opts, &err));
            REQUIRE_FALSE(err.empty());
        }
    }

    SECTION("Optional upscaler backend flags (dlss, fsr, xess) parse cleanly") {
        for (const auto& [name, expected] : std::vector<std::pair<const char*, UpscalerBackend>>{
                 {"dlss", UpscalerBackend::DLSS},
                 {"fsr",  UpscalerBackend::FSR},
                 {"xess", UpscalerBackend::XeSS}}) {
            const char* argv[] = {"usd_vulkan_engine", "--upscaler", name};
            CliOptions opts;
            std::string err;
            REQUIRE(usd_vk::parseCommandLineArgs(3, argv, opts, &err));
            REQUIRE(opts.upscalerConfig.backend == expected);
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

        INIT_APP_OR_SKIP(app, "GUI_Test_CLI_Run", opts.width, opts.height,
                         /*enableValidationLayers=*/true, opts.headless);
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
