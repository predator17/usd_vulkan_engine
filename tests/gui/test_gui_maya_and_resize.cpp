#include "gui/gui_test_harness.hpp"

using Catch::Approx;
using namespace usd_vk;
using namespace usd_vk::gui_test;

// ============================================================================
// Strict Maya Tumble (Alt+LMB ONLY), Plain LMB Marquee Non-Tumble, 360-deg Orbit & Pole Clamps
// ============================================================================

TEST_CASE("GUI Maya 1: Strict Maya Alt+LMB Tumble, Plain LMB Marquee Non-Tumble, 360-deg Orbit & Pole Clamps",
          "[gui][maya][tumble]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_Tumble", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));

    GuiHumanDriver driver(app);
    driver.step(6);

    Camera* cam = app.getCamera();
    Renderer* ren = app.getRenderer();
    VulkanContext* ctx = app.getVulkanContext();
    REQUIRE(cam != nullptr);
    REQUIRE(ren != nullptr);
    REQUIRE(ctx != nullptr);

    const double cx = 760.0;
    const double cy = 360.0;
    driver.moveCursor(static_cast<float>(cx), static_cast<float>(cy), 2);
    REQUIRE_FALSE(ImGui::GetIO().WantCaptureMouse);

    uint32_t w = 0, h = 0;
    std::vector<uint8_t> imgBefore;
    REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgBefore));
    REQUIRE(w == static_cast<uint32_t>(kGuiWidth));
    REQUIRE(h == static_cast<uint32_t>(kGuiHeight));

    // 1. Alt+LMB multi-step drag RIGHT -> azimuth decreases
    const float azBefore = cam->getAzimuth();
    driver.performViewportDrag(GLFW_MOUSE_BUTTON_LEFT, GLFW_MOD_ALT, cx, cy, +120.0, 0.0, 6, ViewportDragMode::Tumble);
    REQUIRE(cam->getAzimuth() == Approx(azBefore - 120.0f * Camera::kDefaultTumbleSensitivity).margin(1e-4f));

    driver.step(4);
    std::vector<uint8_t> imgAfterRight;
    REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgAfterRight));
    const float diffRight = meanAbsDiffRGBA8(imgBefore, imgAfterRight);
    SPDLOG_INFO("GUI Maya 1: Alt+LMB tumble right pixel diff = {:.4f}", diffRight);
    REQUIRE(diffRight > 0.015f);

    // 2. Plain LMB drag (NO Alt) activates ViewportDragMode::Marquee without tumbling camera!
    const float azMid = cam->getAzimuth();
    const float elMid = cam->getElevation();
    driver.marqueeViewportDrag(static_cast<float>(cx + 120.0), static_cast<float>(cy), static_cast<float>(cx),
                               static_cast<float>(cy + 40.0), 0, 6, 3);
    REQUIRE(cam->getAzimuth() == Approx(azMid).margin(1e-5f));
    REQUIRE(cam->getElevation() == Approx(elMid).margin(1e-5f));

    // Alt+LMB multi-step drag LEFT -> azimuth returns cleanly to azBefore
    driver.performViewportDrag(GLFW_MOUSE_BUTTON_LEFT, GLFW_MOD_ALT, cx + 120.0, cy, -120.0, 0.0, 6,
                               ViewportDragMode::Tumble);
    REQUIRE(cam->getAzimuth() == Approx(azMid + 120.0f * Camera::kDefaultTumbleSensitivity).margin(1e-4f));
    REQUIRE(cam->getAzimuth() == Approx(azBefore).margin(1e-3f));

    // 3. Elevation drag down & up (strict Alt+LMB)
    const float elBefore = cam->getElevation();
    driver.performViewportDrag(GLFW_MOUSE_BUTTON_LEFT, GLFW_MOD_ALT, cx, cy, 0.0, +80.0, 4, ViewportDragMode::Tumble);
    REQUIRE(cam->getElevation() > elBefore + 0.1f);

    const float elAfterDown = cam->getElevation();
    driver.performViewportDrag(GLFW_MOUSE_BUTTON_LEFT, GLFW_MOD_ALT, cx, cy + 80.0, 0.0, -140.0, 4,
                               ViewportDragMode::Tumble);
    REQUIRE(cam->getElevation() < elAfterDown - 0.2f);

    // 4. Full 360-degree horizontal orbit
    app.resetCameraToSceneDefault();
    driver.step(2);
    const glm::vec3 posStart = cam->getPosition();
    const double fullTurnPx = static_cast<double>(glm::two_pi<float>() / Camera::kDefaultTumbleSensitivity);
    driver.performViewportDrag(GLFW_MOUSE_BUTTON_LEFT, GLFW_MOD_ALT, cx, cy, fullTurnPx, 0.0, 12,
                               ViewportDragMode::Tumble);
    REQUIRE(cam->getPosition().x == Approx(posStart.x).margin(5e-3f));
    REQUIRE(cam->getPosition().y == Approx(posStart.y).margin(5e-3f));
    REQUIRE(cam->getPosition().z == Approx(posStart.z).margin(5e-3f));

    // 5. Pole clamp safety
    const float maxElevRad = glm::radians(Camera::kMaxElevationDegrees);
    driver.performViewportDrag(GLFW_MOUSE_BUTTON_LEFT, GLFW_MOD_ALT, cx, cy, 0.0, +50000.0, 4,
                               ViewportDragMode::Tumble);
    REQUIRE(cam->getElevation() == Approx(maxElevRad).margin(1e-4f));
    driver.step(2);

    driver.performViewportDrag(GLFW_MOUSE_BUTTON_LEFT, GLFW_MOD_ALT, cx, cy, 0.0, -100000.0, 4,
                               ViewportDragMode::Tumble);
    REQUIRE(cam->getElevation() == Approx(-maxElevRad).margin(1e-4f));
    driver.step(2);

    std::vector<float> hdr;
    REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
    REQUIRE(analyzeHDR(hdr).nonFinite == 0u);
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    driver.detachTracker();
    app.shutdown();
}

// ============================================================================
// Maya Track, Dolly, Scroll Wheel, Chorded Priority, Focus-Loss, Cursor-Enter & F/A/Home
// ============================================================================

TEST_CASE("GUI Maya 2: Track/Dolly/Scroll, Chorded Buttons, Focus-Loss, Cursor-Enter & F/A/Home Framing",
          "[gui][maya][track][dolly][framing]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_TrackDolly", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));

    GuiHumanDriver driver(app);
    driver.step(4);

    Camera* cam = app.getCamera();
    Renderer* ren = app.getRenderer();
    VulkanContext* ctx = app.getVulkanContext();

    const glm::vec3 authoredPos = cam->getPosition();
    const glm::vec3 authoredTarget = cam->getTarget();

    const double cx = 760.0;
    const double cy = 360.0;
    driver.moveCursor(static_cast<float>(cx), static_cast<float>(cy), 2);
    REQUIRE_FALSE(ImGui::GetIO().WantCaptureMouse);

    // 1. Strict Maya Alt+MMB Track (+100, +60): 1:1 pan + verify plain MMB does NOT move camera
    {
        const glm::vec3 targetBefore = cam->getTarget();
        const glm::vec3 camRight = cam->getRight();
        const glm::vec3 camUp = cam->getCameraUp();
        const float rBefore = cam->getRadius();
        const float fovY = ren->getCameraFovY();
        const float expectedScale =
            (2.0f * rBefore * std::tan(glm::radians(fovY) * 0.5f)) / static_cast<float>(kGuiHeight);

        uint32_t w = 0, h = 0;
        std::vector<uint8_t> imgBefore;
        REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgBefore));

        driver.performViewportDrag(GLFW_MOUSE_BUTTON_MIDDLE, GLFW_MOD_ALT, cx, cy, +100.0, +60.0, 5,
                                   ViewportDragMode::Track);

        const glm::vec3 expectedTarget =
            targetBefore - camRight * (100.0f * expectedScale) + camUp * (60.0f * expectedScale);
        REQUIRE(cam->getTarget().x == Approx(expectedTarget.x).margin(5e-3f));
        REQUIRE(cam->getTarget().y == Approx(expectedTarget.y).margin(5e-3f));
        REQUIRE(cam->getTarget().z == Approx(expectedTarget.z).margin(5e-3f));

        driver.step(3);
        std::vector<uint8_t> imgAfter;
        REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgAfter));
        REQUIRE(meanAbsDiffRGBA8(imgBefore, imgAfter) > 0.01f);

        // Plain MMB without Alt must NOT move camera!
        const glm::vec3 targetBeforePlainMmb = cam->getTarget();
        driver.dragMouse(GLFW_MOUSE_BUTTON_MIDDLE, 0, static_cast<float>(cx + 100.0), static_cast<float>(cy + 60.0),
                         -100.0f, -60.0f, 5);
        REQUIRE(app.getActiveDragMode() == ViewportDragMode::None);
        REQUIRE(cam->getTarget().x == Approx(targetBeforePlainMmb.x).margin(1e-5f));
        REQUIRE(cam->getTarget().y == Approx(targetBeforePlainMmb.y).margin(1e-5f));
        REQUIRE(cam->getTarget().z == Approx(targetBeforePlainMmb.z).margin(1e-5f));

        // Alt+MMB reverse pan returns target cleanly to targetBefore
        driver.performViewportDrag(GLFW_MOUSE_BUTTON_MIDDLE, GLFW_MOD_ALT, cx + 100.0, cy + 60.0, -100.0, -60.0, 5,
                                   ViewportDragMode::Track);
        REQUIRE(cam->getTarget().x == Approx(targetBefore.x).margin(5e-3f));
        REQUIRE(cam->getTarget().y == Approx(targetBefore.y).margin(5e-3f));
        REQUIRE(cam->getTarget().z == Approx(targetBefore.z).margin(5e-3f));
    }

    // 2. Strict Maya Alt+RMB Dolly IN/OUT + verify plain RMB does NOT move camera + Wheel Zoom without Alt
    {
        const float r0 = cam->getRadius();
        driver.performViewportDrag(GLFW_MOUSE_BUTTON_RIGHT, GLFW_MOD_ALT, cx, cy, +120.0, 0.0, 4,
                                   ViewportDragMode::Dolly);
        const float expectedIn = r0 * std::exp(-120.0f * Camera::kDefaultDollySensitivity);
        REQUIRE(cam->getRadius() == Approx(expectedIn).margin(1e-3f));
        REQUIRE(cam->getRadius() < r0);

        // Plain RMB without Alt must NOT move camera!
        const float rLocked = cam->getRadius();
        driver.dragMouse(GLFW_MOUSE_BUTTON_RIGHT, 0, static_cast<float>(cx + 120.0), static_cast<float>(cy), -120.0f,
                         0.0f, 4);
        REQUIRE(app.getActiveDragMode() == ViewportDragMode::None);
        REQUIRE(cam->getRadius() == Approx(rLocked).margin(1e-5f));

        // Alt+RMB Dolly OUT returns radius to r0
        driver.performViewportDrag(GLFW_MOUSE_BUTTON_RIGHT, GLFW_MOD_ALT, cx + 120.0, cy, -120.0, 0.0, 4,
                                   ViewportDragMode::Dolly);
        REQUIRE(cam->getRadius() == Approx(r0).margin(1e-3f));

        // Mouse wheel continues to Dolly without Alt
        driver.moveCursor(static_cast<float>(cx), static_cast<float>(cy), 1);
        app.simulateScroll(+3.0);
        REQUIRE(cam->getRadius() < r0);
        app.simulateScroll(-3.0);
        REQUIRE(cam->getRadius() == Approx(r0).margin(1e-3f));
    }

    // 3. Chorded mouse button priority: LMB > MMB > RMB
    {
        driver.moveCursor(static_cast<float>(cx), static_cast<float>(cy), 1);
        app.simulateMouseButton(GLFW_MOUSE_BUTTON_RIGHT, GLFW_PRESS, GLFW_MOD_ALT);
        REQUIRE(app.getActiveDragMode() == ViewportDragMode::Dolly);

        app.simulateMouseButton(GLFW_MOUSE_BUTTON_MIDDLE, GLFW_PRESS, GLFW_MOD_ALT);
        REQUIRE(app.getActiveDragMode() == ViewportDragMode::Track);

        app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, GLFW_MOD_ALT);
        REQUIRE(app.getActiveDragMode() == ViewportDragMode::Tumble);

        app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, GLFW_MOD_ALT);
        REQUIRE(app.getActiveDragMode() == ViewportDragMode::Track);

        app.simulateMouseButton(GLFW_MOUSE_BUTTON_MIDDLE, GLFW_RELEASE, GLFW_MOD_ALT);
        REQUIRE(app.getActiveDragMode() == ViewportDragMode::Dolly);

        app.simulateMouseButton(GLFW_MOUSE_BUTTON_RIGHT, GLFW_RELEASE, 0);
        REQUIRE(app.getActiveDragMode() == ViewportDragMode::None);
        REQUIRE_FALSE(app.isMouseDragging());
        driver.step(1);
    }

    // 4. Focus-loss cancels active drag cleanly (simulateWindowFocus(false))
    {
        driver.moveCursor(static_cast<float>(cx), static_cast<float>(cy), 1);
        app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, GLFW_MOD_ALT);
        REQUIRE(app.getActiveDragMode() == ViewportDragMode::Tumble);
        REQUIRE(app.isMouseDragging());

        app.simulateWindowFocus(false);
        REQUIRE(app.getActiveDragMode() == ViewportDragMode::None);
        REQUIRE_FALSE(app.isMouseDragging());

        const float azLocked = cam->getAzimuth();
        driver.moveCursor(static_cast<float>(cx + 150.0), static_cast<float>(cy + 80.0), 2);
        REQUIRE(cam->getAzimuth() == azLocked);

        app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
        app.simulateWindowFocus(true);
        driver.step(1);
    }

    // 5. Cursor leave/enter resets stale delta tracking without camera jump
    {
        driver.moveCursor(static_cast<float>(cx), static_cast<float>(cy), 1);
        const float azBeforeLeave = cam->getAzimuth();
        const float elBeforeLeave = cam->getElevation();

        app.simulateCursorEnter(false);
        driver.step(1);
        app.simulateCursorEnter(true);
        driver.moveCursor(static_cast<float>(cx + 240.0), static_cast<float>(cy - 140.0), 1);
        REQUIRE(cam->getAzimuth() == azBeforeLeave);
        REQUIRE(cam->getElevation() == elBeforeLeave);
    }

    // 6. 'F' (selected prim vs whole scene), 'A' (whole scene), 'Home' (authored camera)
    {
        const glm::vec3 sceneCenter = 0.5f * (app.getScene()->getMinBounds() + app.getScene()->getMaxBounds());

        // Select TallBox in Scene Outliner via real mouse clicks!
        driver.clickViewCheckbox("Scene Outliner");
        driver.step(2);
        driver.clickTreeArrow("Scene Outliner", "Geometry");
        driver.step(1);
        driver.clickTreeLabel("Scene Outliner", "TallBox");
        driver.step(1);
        REQUIRE(app.getSelectedPrimPath() == "/World/Geometry/TallBox");

        glm::vec3 tallBoxCenter(0.0f);
        bool foundTallBox = false;
        for (const auto& node : app.getScene()->getHierarchy()) {
            if (node.primPath == "/World/Geometry/TallBox" && node.worldBounds.isValid()) {
                tallBoxCenter = node.worldBounds.getCenter();
                foundTallBox = true;
                break;
            }
        }
        REQUIRE(foundTallBox);
        REQUIRE(glm::length(tallBoxCenter - sceneCenter) > 0.1f);

        // Pan camera away, press 'F' -> frames selected TallBox bounds!
        driver.moveCursor(static_cast<float>(cx), static_cast<float>(cy), 1);
        driver.performViewportDrag(GLFW_MOUSE_BUTTON_MIDDLE, GLFW_MOD_ALT, cx, cy, +250.0, +160.0, 3,
                                   ViewportDragMode::Track);
        driver.pressKey(GLFW_KEY_F);
        REQUIRE(cam->getTarget().x == Approx(tallBoxCenter.x).margin(5e-3f));
        REQUIRE(cam->getTarget().y == Approx(tallBoxCenter.y).margin(5e-3f));
        REQUIRE(cam->getTarget().z == Approx(tallBoxCenter.z).margin(5e-3f));

        // Press 'A' -> frames full scene bounds (ignoring prim selection)!
        driver.pressKey(GLFW_KEY_A);
        REQUIRE(cam->getTarget().x == Approx(sceneCenter.x).margin(5e-3f));
        REQUIRE(cam->getTarget().y == Approx(sceneCenter.y).margin(5e-3f));
        REQUIRE(cam->getTarget().z == Approx(sceneCenter.z).margin(5e-3f));

        // Clear prim selection, move away, press 'F' -> falls back to framing whole scene
        app.setSelectedPrimPath({});
        driver.performViewportDrag(GLFW_MOUSE_BUTTON_MIDDLE, GLFW_MOD_ALT, cx, cy, -220.0, -120.0, 3,
                                   ViewportDragMode::Track);
        driver.pressKey(GLFW_KEY_F);
        REQUIRE(cam->getTarget().x == Approx(sceneCenter.x).margin(5e-3f));
        REQUIRE(cam->getTarget().y == Approx(sceneCenter.y).margin(5e-3f));
        REQUIRE(cam->getTarget().z == Approx(sceneCenter.z).margin(5e-3f));

        // Press 'Home' -> restores authored USD MainCamera pose
        driver.pressKey(GLFW_KEY_HOME);
        REQUIRE(cam->getPosition().x == Approx(authoredPos.x).margin(5e-3f));
        REQUIRE(cam->getPosition().y == Approx(authoredPos.y).margin(5e-3f));
        REQUIRE(cam->getPosition().z == Approx(authoredPos.z).margin(5e-3f));
        REQUIRE(cam->getTarget().x == Approx(authoredTarget.x).margin(5e-3f));
        REQUIRE(cam->getTarget().y == Approx(authoredTarget.y).margin(5e-3f));
        REQUIRE(cam->getTarget().z == Approx(authoredTarget.z).margin(5e-3f));
    }

    REQUIRE(ctx->getValidationErrorCount() == 0u);
    driver.detachTracker();
    app.shutdown();
}

// ============================================================================
// Live Resize + 0x0 Minimize/Restore (Upscaler toggled via REAL UI Combo!) +
// Responsive PlaybackControls Re-anchoring + Zero VMA Leak
// ============================================================================

TEST_CASE(
    "GUI Maya 3: Live Resize, 0x0 Minimize/Restore, UI-Toggled TAAU, PlaybackControls Re-anchoring & Zero VMA Leak",
    "[gui][resize][taau][vram]") {
    Application app;
    app.setIniPersistenceEnabled(false);
    // Live mapped GLFW window with input locked so stray desktop OS mouse movement cannot interfere.
    INIT_APP_OR_SKIP(app, "GUI_Test_Resize", 960, 540, /*validation=*/true, /*headless=*/false);
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));

    GuiHumanDriver driver(app);
    driver.step(4);

    Renderer* ren = app.getRenderer();
    VulkanContext* ctx = app.getVulkanContext();
    Camera* cam = app.getCamera();

    int initW = 960, initH = 540;
    glfwGetFramebufferSize(app.getWindow(), &initW, &initH);
    const uint32_t baseW = static_cast<uint32_t>(std::max(1, initW));
    const uint32_t baseH = static_cast<uint32_t>(std::max(1, initH));

    ctx->waitIdle();
    VmaTotalStatistics baseVma{};
    vmaCalculateStatistics(ctx->getVmaAllocator(), &baseVma);
    const uint32_t baseAllocCount = baseVma.total.statistics.allocationCount;
    const VkDeviceSize baseAllocBytes = baseVma.total.statistics.allocationBytes;

    auto verifySize = [&](uint32_t reqW, uint32_t reqH, bool expectUpscaled) {
        app.simulateFramebufferResize(reqW, reqH);
        driver.step(4);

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

        // Verify PlaybackControls re-anchors cleanly at bottom-center inside the resized viewport
        ImGuiWindow* pbWin = ImGui::FindWindowByName("PlaybackControls");
        REQUIRE(pbWin != nullptr);
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        REQUIRE(vp != nullptr);
        const float expectedCenterX = vp->WorkPos.x + vp->WorkSize.x * 0.5f;
        const float actualCenterX = pbWin->Pos.x + pbWin->Size.x * 0.5f;
        REQUIRE(actualCenterX == Approx(expectedCenterX).margin(8.0f));
        REQUIRE(pbWin->Pos.y + pbWin->Size.y <= vp->WorkPos.y + vp->WorkSize.y + 1.0f);
        REQUIRE(pbWin->Size.x <= vp->WorkSize.x + 1.0f);

        const vk::Extent2D renderExt = ren->getInternalRenderExtent();
        if (expectUpscaled) {
            REQUIRE(ren->isUpscalerActive());
            const vk::Extent2D expectedRenderExt =
                TemporalUpscaler::computeRenderExtent(expectedW, expectedH, ren->getUpscalerConfig().renderScale);
            REQUIRE(renderExt.width == expectedRenderExt.width);
            REQUIRE(renderExt.height == expectedRenderExt.height);
            if (static_cast<uint64_t>(expectedW) * expectedH >=
                static_cast<uint64_t>(TemporalUpscaler::kAdaptiveFloorRefWidth) *
                    TemporalUpscaler::kAdaptiveFloorRefHeight) {
                REQUIRE(renderExt.width < expectedW);
                REQUIRE(renderExt.height < expectedH);
            } else {
                REQUIRE(renderExt.width <= expectedW);
                REQUIRE(renderExt.height <= expectedH);
            }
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
        SPDLOG_INFO("GUI Resize {}x{} (taau={}, internal={}x{}): meanLum={:.4f}, nonFinite={}, valErr={}", capW, capH,
                    expectUpscaled ? "0.67x" : "off", renderExt.width, renderExt.height, m.meanLum, m.nonFinite,
                    ctx->getValidationErrorCount());
        REQUIRE(m.nonFinite == 0u);
        REQUIRE(m.meanLum > 0.02f);
        REQUIRE(ctx->getValidationErrorCount() == 0u);
    };

    // Part A: Native resolution resize sequence + 0x0 minimize/restore
    verifySize(800u, 600u, false);
    verifySize(1152u, 480u, false);
    verifySize(500u, 700u, false);

    app.simulateFramebufferResize(0u, 0u);
    REQUIRE(ren->isMinimized());
    const uint64_t framesBeforeMin = app.getRenderedFrameCount();
    driver.step(3);
    REQUIRE(app.getRenderedFrameCount() == framesBeforeMin);
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    verifySize(baseW, baseH, false);
    REQUIRE_FALSE(ren->isMinimized());

    // Part B: Toggle Upscaler -> Builtin TAAU & Render Scale -> 67% via REAL ImGui Combo dropdowns!
    driver.clickViewCheckbox("Lumen GI & Render Controls");
    driver.step(2);
    REQUIRE(app.getUI()->isGIControlsVisible());

    driver.selectComboItem("Lumen GI Controls", "Upscaler", "Builtin TAAU");
    driver.selectComboItem("Lumen GI Controls", "Render Scale", "67% (Quality)");
    driver.step(4);
    REQUIRE(ren->isUpscalerActive());
    REQUIRE(ren->getUpscalerConfig().backend == UpscalerBackend::BuiltinTAAU);
    REQUIRE(ren->getUpscalerConfig().renderScale == Approx(0.67f));

    // Verify >= 720p preserves strictly sub-native 0.67x (858x482) while compact viewports honor the adaptive floor
    verifySize(1280u, 720u, true);
    verifySize(800u, 600u, true);
    verifySize(1152u, 480u, true);
    verifySize(500u, 700u, true);

    app.simulateFramebufferResize(0u, 0u);
    REQUIRE(ren->isMinimized());
    const uint64_t framesBeforeMinTaau = app.getRenderedFrameCount();
    driver.step(2);
    REQUIRE(app.getRenderedFrameCount() == framesBeforeMinTaau);

    // Restore base size, switch Upscaler back to Off (Native) via REAL Combo, and assert zero VMA leak!
    verifySize(baseW, baseH, true);
    driver.selectComboItem("Lumen GI Controls", "Upscaler", "Off (Native)");
    driver.step(4);
    REQUIRE_FALSE(ren->isUpscalerActive());
    verifySize(baseW, baseH, false);
    ctx->waitIdle();

    VmaTotalStatistics afterVma{};
    vmaCalculateStatistics(ctx->getVmaAllocator(), &afterVma);
    SPDLOG_INFO("GUI Resize VMA check: base={} allocs ({:.2f} MiB) -> after={} allocs ({:.2f} MiB)", baseAllocCount,
                baseAllocBytes / (1024.0 * 1024.0), afterVma.total.statistics.allocationCount,
                afterVma.total.statistics.allocationBytes / (1024.0 * 1024.0));
    REQUIRE(afterVma.total.statistics.allocationCount <= baseAllocCount);
    REQUIRE(afterVma.total.statistics.allocationBytes <= baseAllocBytes + 2ull * 1024ull * 1024ull);
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    driver.detachTracker();
    app.shutdown();
}

// ============================================================================
// Issue #6: Compact-Viewport (798x448) Responsive Stats HUD & PlaybackControls
// ============================================================================

TEST_CASE(
    "GUI Maya 4 (Issue #6): Compact 798x448 responsive Stats 2-line HUD, slim PlaybackControls & 1280x720 restore",
    "[gui][resize][hud][issue6]") {
    Application app;
    app.setIniPersistenceEnabled(false);
    INIT_APP_OR_SKIP(app, "GUI_Test_CompactHUD", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));
    // HUD layout & resize checks don't depend on multi-bounce GI; RenderMode::Solid keeps software llvmpipe CI fast.
    app.setRenderMode(RenderMode::Solid);

    // 0. Frame-1 launch at 1280x720 (1.0x logical DPI) must preserve a pre-seeded imgui.ini Stats position
    //    while enforcing full 320x280 size even if imgui.ini recorded a stale compact Size=210,58.
    const float origHostDpi = ImGui::GetStyle().FontScaleDpi;
    ImGui::GetStyle().FontScaleDpi = 1.0f;
    ImGui::LoadIniSettingsFromMemory("[Window][Stats]\nPos=420,180\nSize=210,58\nCollapsed=0\n");

    GuiHumanDriver driver(app);
    driver.step(4);

    ImGuiUI* ui = app.getUI();
    VulkanContext* ctx = app.getVulkanContext();
    REQUIRE(ui != nullptr);
    REQUIRE(ui->isStatsVisible());
    REQUIRE_FALSE(ui->isStatsCompact());

    ImGuiWindow* statsFull = ImGui::FindWindowByName("Stats");
    ImGuiWindow* pbFull = ImGui::FindWindowByName("PlaybackControls");
    REQUIRE(statsFull != nullptr);
    REQUIRE(pbFull != nullptr);
    REQUIRE(statsFull->Pos.x == Approx(420.0f).margin(2.0f));
    REQUIRE(statsFull->Pos.y == Approx(180.0f).margin(2.0f));
    REQUIRE(statsFull->Size.x == Approx(320.0f).margin(2.0f));
    REQUIRE(statsFull->Size.y >= 260.0f);
    const float fullStatsHeight = statsFull->Size.y;
    const float fullPbHeight = pbFull->Size.y;

    // 0b. Dragged Stats position must clamp back inside WorkArea IMMEDIATELY on Frame 1 when viewport shrinks
    //     (zero 1-frame off-screen flash while still non-compact).
    ImGui::SetWindowPos("Stats", ImVec2(940.0f, 420.0f));
    driver.step(2);
    app.simulateFramebufferResize(1050u, 580u);
    driver.step(1);
    const ImGuiViewport* vpShrunk = ImGui::GetMainViewport();
    REQUIRE(vpShrunk != nullptr);
    REQUIRE_FALSE(ui->isStatsCompact());
    REQUIRE(statsFull->Pos.x >= vpShrunk->WorkPos.x - 1.0f);
    REQUIRE(statsFull->Pos.y >= std::max(vpShrunk->WorkPos.y, ImGui::GetFrameHeight()) - 1.0f);
    REQUIRE(statsFull->Pos.x + statsFull->Size.x <= vpShrunk->WorkPos.x + vpShrunk->WorkSize.x + 1.0f);
    REQUIRE(statsFull->Pos.y + statsFull->Size.y <= vpShrunk->WorkPos.y + vpShrunk->WorkSize.y + 1.0f);

    // 0c. 1280x720 @ 1.5x DPI (853x480 logical px) must engage compact logical HUD
    app.simulateFramebufferResize(static_cast<uint32_t>(kGuiWidth), static_cast<uint32_t>(kGuiHeight));
    ImGui::GetStyle().FontScaleDpi = 1.5f;
    driver.step(3);
    REQUIRE(ui->isStatsCompact());
    ImGui::GetStyle().FontScaleDpi = 1.0f;
    driver.step(3);
    REQUIRE_FALSE(ui->isStatsCompact());

    // 1. Resize down to compact 798x448 viewport (exact Issue #6 window size)
    app.simulateFramebufferResize(798u, 448u);
    driver.step(4);

    REQUIRE(ui->isStatsCompact());
    ImGuiWindow* statsCompact = ImGui::FindWindowByName("Stats");
    ImGuiWindow* pbCompact = ImGui::FindWindowByName("PlaybackControls");
    const ImGuiViewport* vpCompact = ImGui::GetMainViewport();
    REQUIRE(statsCompact != nullptr);
    REQUIRE(pbCompact != nullptr);
    REQUIRE(vpCompact != nullptr);

    // Compact 2-line Stats HUD: strictly below main menu bar, small vertical footprint, center unobstructed
    const float curDpi = (ImGui::GetStyle().FontScaleDpi > 0.1f) ? ImGui::GetStyle().FontScaleDpi : 1.0f;
    const float menuBarH = ImGui::GetFrameHeight();
    REQUIRE(statsCompact->Pos.y >= menuBarH);
    REQUIRE(statsCompact->Size.y < 100.0f * curDpi);
    REQUIRE(statsCompact->Size.y < fullStatsHeight * 0.40f);
    const float vpCompactArea = std::max(1.0f, vpCompact->Size.x * vpCompact->Size.y);
    const float compactAreaFrac = (statsCompact->Size.x * statsCompact->Size.y) / vpCompactArea;
    REQUIRE(compactAreaFrac < 0.08f * curDpi * curDpi);
    const float centerX = vpCompact->WorkPos.x + vpCompact->WorkSize.x * 0.5f;
    const float centerY = vpCompact->WorkPos.y + vpCompact->WorkSize.y * 0.5f;
    const bool statsCoversCenter =
        (centerX >= statsCompact->Pos.x && centerX <= statsCompact->Pos.x + statsCompact->Size.x &&
         centerY >= statsCompact->Pos.y && centerY <= statsCompact->Pos.y + statsCompact->Size.y);
    REQUIRE_FALSE(statsCoversCenter);

    // Compact PlaybackControls: slimmer height, bottom-centered, all interactive controls still usable
    REQUIRE(pbCompact->Size.y < fullPbHeight);
    const float pbActualCenterX = pbCompact->Pos.x + pbCompact->Size.x * 0.5f;
    REQUIRE(pbActualCenterX == Approx(centerX).margin(8.0f));
    REQUIRE(pbCompact->Pos.y + pbCompact->Size.y <= vpCompact->WorkPos.y + vpCompact->WorkSize.y + 1.0f);
    REQUIRE(pbCompact->Size.x <= vpCompact->WorkSize.x + 1.0f);

    const bool loopBefore = ui->isLoop();
    driver.clickWidget("PlaybackControls", "Loop");
    driver.step(2);
    REQUIRE(ui->isLoop() == !loopBefore);
    driver.clickWidget("PlaybackControls", "Loop");
    driver.step(2);
    REQUIRE(ui->isLoop() == loopBefore);

    // 2. Expand & collapse Stats interactively on compact viewport via '+' / '-' buttons,
    //    even with an extra-long GPU device name & High-DPI (1.5x) font scale!
    const std::string origGpuName = ui->getGpuDeviceName();
    ui->setGpuDeviceName("AMD Radeon(TM) RX 7900 XTX Workstation Edition (24GB)");
    ImGui::GetStyle().FontScaleDpi = 1.5f;
    driver.step(2);

    driver.clickWidget("Stats", "+##ExpandStats");
    driver.step(2);
    REQUIRE(ui->isStatsExpandedInCompact());
    REQUIRE_FALSE(ui->isStatsCompact());
    REQUIRE(statsCompact->Size.y >= 200.0f);

    // Clicking '-' must succeed even with a 53-char GPU string at 1.5x DPI (left-anchored before GPU text)
    driver.clickWidget("Stats", "-##CollapseStats");
    driver.step(2);
    REQUIRE_FALSE(ui->isStatsExpandedInCompact());
    REQUIRE(ui->isStatsCompact());
    REQUIRE(statsCompact->Size.y < 140.0f);

    // Narrow HiDPI 360x300 @ 1.5x DPI must keep PlaybackControls strictly inside WorkSize.x
    app.simulateFramebufferResize(360u, 300u);
    driver.step(3);
    const ImGuiViewport* vpNarrowHiDpi = ImGui::GetMainViewport();
    REQUIRE(vpNarrowHiDpi != nullptr);
    REQUIRE(ui->isStatsCompact());
    REQUIRE(pbCompact->Size.x <= vpNarrowHiDpi->WorkSize.x + 1.0f);

    ImGui::GetStyle().FontScaleDpi = 1.0f;
    ui->setGpuDeviceName(origGpuName);
    app.simulateFramebufferResize(798u, 448u);
    driver.step(2);
    REQUIRE(statsCompact->Size.y < 100.0f);

    // 2b. Resizing down while expanded in compact mode (including < 196px tiny viewport) must
    //     dynamically re-clamp Stats inside the viewport with zero overflow.
    driver.clickWidget("Stats", "+##ExpandStats");
    driver.step(2);
    REQUIRE(ui->isStatsExpandedInCompact());
    for (const auto& [tw, th] : std::array<std::pair<uint32_t, uint32_t>, 2>{{{400u, 240u}, {160u, 140u}}}) {
        app.simulateFramebufferResize(tw, th);
        driver.step(3);
        const ImGuiViewport* vpTiny = ImGui::GetMainViewport();
        REQUIRE(vpTiny != nullptr);
        REQUIRE(statsCompact->Size.x <= vpTiny->WorkSize.x + 1.0f);
        REQUIRE(statsCompact->Pos.y + statsCompact->Size.y <= vpTiny->WorkPos.y + vpTiny->WorkSize.y + 1.0f);
        REQUIRE(pbCompact->Size.x <= vpTiny->WorkSize.x + 1.0f);
    }

    // 2c. Hiding Stats while expanded, resizing up to >= 960x540, then back down to 798x448 & re-showing
    //     must reset m_statsExpandedInCompact cleanly back to the compact 2-line HUD.
    ui->showStats(false);
    driver.step(2);
    REQUIRE_FALSE(ui->isStatsVisible());
    REQUIRE_FALSE(ui->isStatsCompact());
    app.simulateFramebufferResize(static_cast<uint32_t>(kGuiWidth), static_cast<uint32_t>(kGuiHeight));
    driver.step(2);
    app.simulateFramebufferResize(798u, 448u);
    driver.step(2);
    ui->showStats(true);
    driver.step(2);
    REQUIRE(ui->isStatsVisible());
    REQUIRE_FALSE(ui->isStatsExpandedInCompact());
    REQUIRE(ui->isStatsCompact());
    REQUIRE(statsCompact->Size.y < 100.0f);

    // 2d. Extreme aspect ratios (wide-short 1100x400, tall-narrow 500x800, narrow 360x300)
    //     all engage compact Stats HUD and keep PlaybackControls inside viewport width.
    for (const auto& [w, h] :
         std::array<std::pair<uint32_t, uint32_t>, 3>{{{1100u, 400u}, {500u, 800u}, {360u, 300u}}}) {
        app.simulateFramebufferResize(w, h);
        driver.step(3);
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        REQUIRE(vp != nullptr);
        REQUIRE(ui->isStatsCompact());
        REQUIRE(statsCompact->Size.y < 100.0f);
        REQUIRE(pbCompact->Size.x <= vp->WorkSize.x + 1.0f);
    }

    // 3. Resize back to 1280x720 -> full Stats & standard PlaybackControls restore with zero Outliner overlap
    app.simulateFramebufferResize(static_cast<uint32_t>(kGuiWidth), static_cast<uint32_t>(kGuiHeight));
    driver.step(4);
    REQUIRE_FALSE(ui->isStatsCompact());
    REQUIRE(statsCompact->Size.y >= 260.0f);
    REQUIRE(statsCompact->Size.x == Approx(320.0f).margin(4.0f));
    REQUIRE(pbCompact->Size.y == Approx(fullPbHeight).margin(2.0f));

    driver.clickViewCheckbox("Scene Outliner");
    driver.step(2);
    REQUIRE(ui->isSceneOutlinerVisible());
    GuiHumanDriver::requireNoWindowOverlap({"Stats", "Scene Outliner"});

    ImGui::GetStyle().FontScaleDpi = origHostDpi;
    REQUIRE(ctx->getValidationErrorCount() == 0u);
    driver.detachTracker();
    app.shutdown();
}
