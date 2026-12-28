#include "gui/gui_test_harness.hpp"

#include <atomic>
#include <fstream>

using Catch::Approx;
using namespace usd_vk;
using namespace usd_vk::gui_test;

// ============================================================================
// Scene Outliner: Expand/Collapse, Select, Frame (F) SmallButton, Double-Click, ##vis + HDR Diff
// ============================================================================

TEST_CASE("GUI usdview 1: Scene Outliner Expand/Collapse, Select, Frame (F), Double-Click & Visibility Toggle",
          "[gui][usdview][outliner][widgets]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_Outliner", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));

    GuiHumanDriver driver(app);
    driver.step(6);

    VulkanContext* ctx = app.getVulkanContext();
    Renderer* ren = app.getRenderer();
    Scene* scene = app.getScene();
    Camera* cam = app.getCamera();

    // Open Scene Outliner via View menu and verify zero default overlap with Stats!
    REQUIRE_FALSE(app.getUI()->isSceneOutlinerVisible());
    driver.clickViewCheckbox("Scene Outliner");
    driver.step(2);
    REQUIRE(app.getUI()->isSceneOutlinerVisible());
    GuiHumanDriver::requireNoWindowOverlap({"Stats", "Scene Outliner"});

    // 1. Expand /World/Geometry via real arrow click -> collapse -> re-expand
    //    Wait past double-click window between separate clicks so arrow toggles are distinct clicks.
    REQUIRE_FALSE(driver.findWidget("Scene Outliner", "TallBox").has_value());
    driver.clickTreeArrow("Scene Outliner", "Geometry");
    driver.waitPastDoubleClickWindow();
    REQUIRE(driver.findWidget("Scene Outliner", "TallBox").has_value());

    // Collapse Geometry via real arrow click -> TallBox disappears from hierarchy view
    driver.clickTreeArrow("Scene Outliner", "Geometry");
    driver.waitPastDoubleClickWindow();
    REQUIRE_FALSE(driver.findWidget("Scene Outliner", "TallBox").has_value());

    // Re-expand Geometry via real arrow click
    driver.clickTreeArrow("Scene Outliner", "Geometry");
    driver.waitPastDoubleClickWindow();
    REQUIRE(driver.findWidget("Scene Outliner", "TallBox").has_value());

    // 2. Single-click prim label -> selects prim, displays "Frame (F)" SmallButton without toggling open
    REQUIRE(app.getSelectedPrimPath().empty());
    REQUIRE_FALSE(driver.findWidget("Scene Outliner", "Frame (F)").has_value());
    driver.clickTreeLabel("Scene Outliner", "TallBox");
    driver.step(1);
    REQUIRE(app.getSelectedPrimPath() == "/World/Geometry/TallBox");
    REQUIRE(app.getUI()->getSelectedPrimPath() == "/World/Geometry/TallBox");
    REQUIRE(driver.findWidget("Scene Outliner", "Frame (F)").has_value());

    // Locate TallBox & ShortBox bounds for exact camera-framing verification
    glm::vec3 tallBoxCenter(0.0f);
    glm::vec3 shortBoxCenter(0.0f);
    bool foundTall = false;
    bool foundShort = false;
    for (const auto& node : scene->getHierarchy()) {
        if (node.primPath == "/World/Geometry/TallBox" && node.worldBounds.isValid()) {
            tallBoxCenter = node.worldBounds.getCenter();
            foundTall = true;
        }
        if (node.primPath == "/World/Geometry/ShortBox" && node.worldBounds.isValid()) {
            shortBoxCenter = node.worldBounds.getCenter();
            foundShort = true;
        }
    }
    REQUIRE(foundTall);
    REQUIRE(foundShort);
    REQUIRE(glm::length(tallBoxCenter - shortBoxCenter) > 0.2f);

    // 3. Move camera away, click "Frame (F)" SmallButton -> frames TallBox bounds!
    driver.performViewportDrag(GLFW_MOUSE_BUTTON_MIDDLE, GLFW_MOD_ALT, 760.0, 360.0, +240.0, +120.0, 3,
                               ViewportDragMode::Track);
    REQUIRE(glm::length(cam->getTarget() - tallBoxCenter) > 0.2f);

    driver.clickWidget("Scene Outliner", "Frame (F)");
    driver.step(1);
    REQUIRE(cam->getTarget().x == Approx(tallBoxCenter.x).margin(5e-3f));
    REQUIRE(cam->getTarget().y == Approx(tallBoxCenter.y).margin(5e-3f));
    REQUIRE(cam->getTarget().z == Approx(tallBoxCenter.z).margin(5e-3f));

    // 4. Move camera away, press F hotkey -> frames selected TallBox bounds!
    driver.performViewportDrag(GLFW_MOUSE_BUTTON_MIDDLE, GLFW_MOD_ALT, 760.0, 360.0, -240.0, -100.0, 3,
                               ViewportDragMode::Track);
    driver.moveCursorToOpenViewport();
    driver.pressKey(GLFW_KEY_F);
    REQUIRE(cam->getTarget().x == Approx(tallBoxCenter.x).margin(5e-3f));
    REQUIRE(cam->getTarget().y == Approx(tallBoxCenter.y).margin(5e-3f));
    REQUIRE(cam->getTarget().z == Approx(tallBoxCenter.z).margin(5e-3f));

    // 4b. Move camera away, invoke Edit -> Frame Selected menu -> frames selected TallBox bounds!
    driver.performViewportDrag(GLFW_MOUSE_BUTTON_MIDDLE, GLFW_MOD_ALT, 760.0, 360.0, +200.0, +90.0, 3,
                               ViewportDragMode::Track);
    REQUIRE(glm::length(cam->getTarget() - tallBoxCenter) > 0.2f);
    driver.openMenuPath({"Edit", "Frame Selected"});
    driver.step(1);
    REQUIRE(GuiCoverageLedger::instance().hasMenuItem("Edit > Frame Selected"));
    REQUIRE(cam->getTarget().x == Approx(tallBoxCenter.x).margin(5e-3f));
    REQUIRE(cam->getTarget().y == Approx(tallBoxCenter.y).margin(5e-3f));
    REQUIRE(cam->getTarget().z == Approx(tallBoxCenter.z).margin(5e-3f));

    // 5. Double-click ShortBox label -> selects ShortBox AND frames ShortBox bounds!
    driver.doubleClickTreeLabel("Scene Outliner", "ShortBox");
    driver.step(1);
    REQUIRE(app.getSelectedPrimPath() == "/World/Geometry/ShortBox");
    REQUIRE(cam->getTarget().x == Approx(shortBoxCenter.x).margin(5e-3f));
    REQUIRE(cam->getTarget().y == Approx(shortBoxCenter.y).margin(5e-3f));
    REQUIRE(cam->getTarget().z == Approx(shortBoxCenter.z).margin(5e-3f));

    // 6. Toggle TallBox ##vis checkbox OFF -> real HDR luminance diff, then back ON!
    const std::string tallBoxPath = "/World/Geometry/TallBox";
    REQUIRE(scene->isPrimVisible(tallBoxPath));
    driver.pressKey(GLFW_KEY_HOME);
    driver.step(6);

    uint32_t w = 0, h = 0;
    std::vector<float> hdrVisible;
    REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdrVisible));

    driver.clickOutlinerVisibilityCheckbox("TallBox");
    REQUIRE_FALSE(scene->isPrimVisible(tallBoxPath));
    ren->resetTemporalHistory();
    driver.step(6);

    std::vector<float> hdrHidden;
    REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdrHidden));
    const float visDelta = meanAbsDiffHDR(hdrVisible, hdrHidden);
    const bool rtActive = ren->isRayTracingActive();
    SPDLOG_INFO("GUI usdview 1 Outliner ##vis hide '{}' meanAbsDiffHDR = {:.5f} (RT={})", tallBoxPath, visDelta,
                rtActive ? "ON" : "OFF");
    const float minVisDelta = rtActive ? 0.015f : 0.008f;
    REQUIRE(visDelta > minVisDelta);

    driver.clickOutlinerVisibilityCheckbox("TallBox");
    REQUIRE(scene->isPrimVisible(tallBoxPath));
    ren->resetTemporalHistory();
    driver.step(4);

    // 7. Double-click a prim with invalid geometry bounds (MainCamera) -> safe camera reset fallback
    REQUIRE(driver.findWidget("Scene Outliner", "MainCamera").has_value());
    driver.doubleClickTreeLabel("Scene Outliner", "MainCamera");
    driver.step(2);
    REQUIRE(app.getSelectedPrimPath() == "/World/MainCamera");
    REQUIRE(std::isfinite(cam->getPosition().x));
    REQUIRE(std::isfinite(cam->getPosition().y));
    REQUIRE(std::isfinite(cam->getPosition().z));
    REQUIRE(std::isfinite(cam->getTarget().x));
    REQUIRE(std::isfinite(cam->getTarget().y));
    REQUIRE(std::isfinite(cam->getTarget().z));

    // 8. Clear selection and invoke Edit -> Frame Selected -> safe scene-bounds fallback!
    driver.openMenuPath({"Edit", "Clear Selection"});
    driver.step(1);
    REQUIRE(app.getSelection().empty());
    const glm::vec3 sceneCenter = scene->getBounds().getCenter();
    driver.performViewportDrag(GLFW_MOUSE_BUTTON_MIDDLE, GLFW_MOD_ALT, 760.0, 360.0, +260.0, +120.0, 3,
                               ViewportDragMode::Track);
    REQUIRE(glm::length(cam->getTarget() - sceneCenter) > 0.2f);
    driver.openMenuPath({"Edit", "Frame Selected"});
    driver.step(1);
    REQUIRE(std::isfinite(cam->getPosition().x));
    REQUIRE(std::isfinite(cam->getPosition().y));
    REQUIRE(std::isfinite(cam->getPosition().z));
    REQUIRE(cam->getTarget().x == Approx(sceneCenter.x).margin(5e-3f));
    REQUIRE(cam->getTarget().y == Approx(sceneCenter.y).margin(5e-3f));
    REQUIRE(cam->getTarget().z == Approx(sceneCenter.z).margin(5e-3f));

    REQUIRE(ctx->getValidationErrorCount() == 0u);
    driver.detachTracker();
    app.shutdown();
}

// ============================================================================
// View -> USD Variants Menu & View -> Scene Cameras Menu + Exact fovY/Roll Preservation
// ============================================================================

TEST_CASE("GUI usdview 2: USD Variants Menu (Deferred UAF-Free), Scene Cameras Menu & Exact UsdGeomCamera fovY/Roll",
          "[gui][usdview][variants][cameras][fovy]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_VariantsCams", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);

    GuiHumanDriver driver(app);
    VulkanContext* ctx = app.getVulkanContext();
    Renderer* ren = app.getRenderer();
    Scene* scene = app.getScene();

    // Part A: Real View -> USD Variants -> /World/ReferencedHero : lodVariant switching
    REQUIRE(app.loadScene(scenePath("04_usd_composition_instancing.usda").string()));
    driver.step(4);

    const size_t highTris = totalSceneTriangles(*scene);
    const uint64_t revBefore = scene->getGeometryRevision();

    driver.openMenuPath({"View", "USD Variants", "/World/ReferencedHero : lodVariant", "low"});
    driver.step(4);
    REQUIRE(scene->getGeometryRevision() > revBefore);
    const size_t lowTris = totalSceneTriangles(*scene);
    SPDLOG_INFO("GUI usdview 2 USD Variants lodVariant: high={} tris -> low={} tris", highTris, lowTris);
    REQUIRE(lowTris < highTris);

    {
        uint32_t w = 0, h = 0;
        std::vector<float> hdr;
        REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
        const ImageMetrics m = analyzeHDR(hdr);
        REQUIRE(m.nonFinite == 0u);
        REQUIRE(m.meanLum > 0.01f);
    }

    driver.openMenuPath({"View", "USD Variants", "/World/ReferencedHero : lodVariant", "high"});
    driver.step(4);
    REQUIRE(totalSceneTriangles(*scene) == highTris);
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    // Part B: Cycle all 3 authored UsdGeomCameras via View -> Scene Cameras
    REQUIRE(app.loadScene(scenePath("05_lumen_gi_alcove_corridor.usda").string()));
    REQUIRE(scene->getCameraCount() == 3u);
    driver.step(2);

    std::vector<std::vector<uint8_t>> camImages(3);
    for (int i = 0; i < 3; ++i) {
        const auto& camInfo = scene->getCameras()[static_cast<size_t>(i)];
        const std::string menuLabel =
            "[" + std::to_string(i) + "] " + (camInfo.name.empty() ? camInfo.primPath : camInfo.name);
        driver.openMenuPath({"View", "Scene Cameras", menuLabel});

        REQUIRE(app.getCamera()->getPosition().x == Approx(camInfo.position.x).margin(1e-3f));
        REQUIRE(app.getCamera()->getPosition().y == Approx(camInfo.position.y).margin(1e-3f));
        REQUIRE(app.getCamera()->getPosition().z == Approx(camInfo.position.z).margin(1e-3f));
        REQUIRE(ren->getCameraFovY() == Approx(camInfo.fovYDegrees).margin(0.05f));

        driver.step(6);
        uint32_t w = 0, h = 0;
        std::vector<float> hdr;
        REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
        REQUIRE(analyzeHDR(hdr).nonFinite == 0u);
        REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, camImages[static_cast<size_t>(i)]));
        REQUIRE(ctx->getValidationErrorCount() == 0u);
    }

    REQUIRE(meanAbsDiffRGBA8(camImages[0], camImages[1]) > 0.01f);
    REQUIRE(meanAbsDiffRGBA8(camImages[1], camImages[2]) > 0.01f);

    // Part C: Exact UsdGeomCamera fovY & subtle authored roll preservation + Maya tumble leveling
    {
        namespace fs = std::filesystem;
        static std::atomic<uint64_t> camTmpCnt{0};
        const fs::path camDir = fs::temp_directory_path() / ("usd_vk_gui_cam_fovy_" + std::to_string(++camTmpCnt));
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
        driver.step(2);
        REQUIRE(scene->getCameraCount() == 2u);

        const auto& landCam = scene->getCameras()[0];
        const auto& portCam = scene->getCameras()[1];
        const float expectedLandFovY = glm::degrees(2.0f * std::atan(24.0f / (2.0f * 24.14f)));
        const float expectedPortFovY = glm::degrees(2.0f * std::atan(36.0f / (2.0f * 35.0f)));
        REQUIRE(landCam.fovYDegrees == Approx(expectedLandFovY).margin(0.05f));
        REQUIRE(portCam.fovYDegrees == Approx(expectedPortFovY).margin(0.05f));

        REQUIRE(ren->getCameraFovY() == Approx(landCam.fovYDegrees).margin(0.05f));
        const float rollRad = glm::radians(0.8f);
        REQUIRE(app.getCamera()->getUp().x == Approx(-std::sin(rollRad)).margin(1e-3f));
        REQUIRE(app.getCamera()->getUp().y == Approx(std::cos(rollRad)).margin(1e-3f));

        // Maya tumble levels authored roll to world +Y
        driver.performViewportDrag(GLFW_MOUSE_BUTTON_LEFT, GLFW_MOD_ALT, 760.0, 360.0, +40.0, 0.0, 3,
                                   ViewportDragMode::Tumble);
        REQUIRE(app.getCamera()->getUp().x == Approx(0.0f).margin(1e-4f));
        REQUIRE(app.getCamera()->getUp().y == Approx(1.0f).margin(1e-4f));
        REQUIRE(app.getCamera()->getUp().z == Approx(0.0f).margin(1e-4f));

        // Home restores authored roll
        driver.pressKey(GLFW_KEY_HOME);
        REQUIRE(app.getCamera()->getUp().x == Approx(-std::sin(rollRad)).margin(1e-3f));

        // Real View -> Scene Cameras -> PortraitCam sets portrait fovY
        driver.openMenuPath({"View", "Scene Cameras", "[1] PortraitCam"});
        REQUIRE(ren->getCameraFovY() == Approx(portCam.fovYDegrees).margin(0.05f));
        REQUIRE(ren->getCameraFovY() > portCam.fovXDegrees + 15.0f);
    }

    REQUIRE(ctx->getValidationErrorCount() == 0u);
    driver.detachTracker();
    app.shutdown();
}

// ============================================================================
// PlaybackControls Complete Timeline + Skeleton Inspector Complete Workflow
// ============================================================================

TEST_CASE("GUI usdview 3: PlaybackControls (Play/Pause, <</>>, Slider, Speed +/- & Ctrl+Click, Loop, Repeat) & "
          "Skeleton Inspector",
          "[gui][usdview][playback][skeleton][widgets]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_PlaybackSkel", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
    REQUIRE(app.loadScene(scenePath("04_usd_composition_instancing.usda").string()));

    GuiHumanDriver driver(app);
    constexpr float kAnimDt = 1.0f / 24.0f;
    driver.step(2, kAnimDt);

    VulkanContext* ctx = app.getVulkanContext();
    Renderer* ren = app.getRenderer();
    Scene* scene = app.getScene();

    // 1. Play / Pause button (">" / "||") & Space hotkey
    const bool playingInitially = app.isPlaying();
    driver.clickWidget("PlaybackControls", playingInitially ? "||" : ">", 0, false, kAnimDt);
    REQUIRE(app.isPlaying() == !playingInitially);

    driver.moveCursorToOpenViewport(kAnimDt);
    driver.pressKey(GLFW_KEY_SPACE, 0, kAnimDt);
    REQUIRE(app.isPlaying() == playingInitially);

    // Pause cleanly, scrub to frame 0 via ##FrameSlider drag to left edge
    if (app.isPlaying()) {
        driver.clickWidget("PlaybackControls", "||", 0, false, kAnimDt);
    }
    REQUIRE_FALSE(app.isPlaying());
    driver.dragSliderToNormalized("PlaybackControls", "##FrameSlider", 0.0f, 4, kAnimDt);
    REQUIRE(scene->getCurrentTimeCode() == Approx(0.0).margin(1.5));

    const auto* spinnerT0 = scene->findMeshByPath("/World/OrbitRig/Arm/Spinner");
    REQUIRE(spinnerT0 != nullptr);
    const glm::vec3 posT0 = glm::vec3(spinnerT0->transform[3]);

    // Click Play (">") -> verify frames advance, then Pause ("||")
    driver.clickWidget("PlaybackControls", ">", 0, false, kAnimDt);
    REQUIRE(app.isPlaying());
    driver.step(6, kAnimDt);
    REQUIRE(scene->getCurrentTimeCode() >= 5.0);
    driver.clickWidget("PlaybackControls", "||", 0, false, kAnimDt);
    REQUIRE_FALSE(app.isPlaying());

    // 2. Scrub ##FrameSlider to ~50% (frame ~60 of 0..120)
    driver.dragSliderToNormalized("PlaybackControls", "##FrameSlider", 0.5f, 5, kAnimDt);
    const double scrubbedFrame = scene->getCurrentTimeCode();
    SPDLOG_INFO("GUI usdview 3 ##FrameSlider scrubbed to frame {:.2f}", scrubbedFrame);
    REQUIRE(scrubbedFrame > 45.0);
    REQUIRE(scrubbedFrame < 75.0);

    // Verify Spinner actually moved from frame 0 pose
    const auto* spinnerMid = scene->findMeshByPath("/World/OrbitRig/Arm/Spinner");
    REQUIRE(spinnerMid != nullptr);
    REQUIRE(glm::length(glm::vec3(spinnerMid->transform[3]) - posT0) > 0.3f);

    // 3. >> and << step buttons + Left/Right press AND GLFW_REPEAT!
    const double beforeStep = scene->getCurrentTimeCode();
    driver.clickWidget("PlaybackControls", ">>", 0, false, kAnimDt);
    REQUIRE(scene->getCurrentTimeCode() == Approx(beforeStep + 1.0).margin(0.15));
    driver.clickWidget("PlaybackControls", "<<", 0, false, kAnimDt);
    REQUIRE(scene->getCurrentTimeCode() == Approx(beforeStep).margin(0.15));

    driver.moveCursorToOpenViewport(kAnimDt);
    driver.pressKey(GLFW_KEY_RIGHT, 0, kAnimDt);
    REQUIRE(scene->getCurrentTimeCode() == Approx(beforeStep + 1.0).margin(0.15));
    driver.pressKey(GLFW_KEY_LEFT, 0, kAnimDt);
    REQUIRE(scene->getCurrentTimeCode() == Approx(beforeStep).margin(0.15));

    // Hold Right key with 4 GLFW_REPEAT events -> advances 5 frames total (1 press + 4 repeats)
    driver.repeatKey(GLFW_KEY_RIGHT, 4, 0, kAnimDt);
    REQUIRE(scene->getCurrentTimeCode() == Approx(beforeStep + 5.0).margin(0.2));
    // Hold Left key with 4 GLFW_REPEAT events -> steps back 5 frames
    driver.repeatKey(GLFW_KEY_LEFT, 4, 0, kAnimDt);
    REQUIRE(scene->getCurrentTimeCode() == Approx(beforeStep).margin(0.2));

    // 4. ##Speed DragFloat: positive drag, reverse negative drag + reverse playback, AND Ctrl+Click numeric entry!
    const float initSpeed = app.getPlaybackSpeed();
    REQUIRE(initSpeed == Approx(1.0f));

    // Drag right -> faster positive speed
    driver.dragFloatHorizontal("PlaybackControls", "##Speed", +30.0f, 6, kAnimDt);
    REQUIRE(app.getPlaybackSpeed() > 1.2f);

    // Wait past double-click window so the next drag on ##Speed doesn't trigger Ctrl/double-click text edit!
    driver.waitPastDoubleClickWindow();

    // Drag far left -> negative reverse speed!
    driver.dragFloatHorizontal("PlaybackControls", "##Speed", -100.0f, 10, kAnimDt);
    REQUIRE(app.getPlaybackSpeed() < -0.5f);

    // Play in reverse -> frame timeCode MUST decrease!
    const double frameBeforeRev = scene->getCurrentTimeCode();
    driver.clickWidget("PlaybackControls", ">", 0, false, kAnimDt);
    REQUIRE(app.isPlaying());
    driver.step(4, kAnimDt);
    REQUIRE(scene->getCurrentTimeCode() < frameBeforeRev - 1.0);
    driver.clickWidget("PlaybackControls", "||", 0, false, kAnimDt);
    REQUIRE_FALSE(app.isPlaying());

    // Ctrl+Click numeric entry on ##Speed -> type "2.00" + Enter -> exact 2.00x!
    driver.setSliderByCtrlClick("PlaybackControls", "##Speed", "2.00", kAnimDt);
    REQUIRE(app.getPlaybackSpeed() == Approx(2.0f).margin(1e-2f));
    driver.setSliderByCtrlClick("PlaybackControls", "##Speed", "1.00", kAnimDt);
    REQUIRE(app.getPlaybackSpeed() == Approx(1.0f).margin(1e-2f));

    // 5. Loop checkbox: OFF stops cleanly at end frame (120.0), ON wraps past 0.0!
    REQUIRE(app.isLoop());
    driver.clickWidget("PlaybackControls", "Loop", 0, false, kAnimDt);
    REQUIRE_FALSE(app.isLoop());

    // Scrub near end (~frame 118) via Ctrl+Click on ##FrameSlider, then play forward
    driver.setSliderByCtrlClick("PlaybackControls", "##FrameSlider", "118.0", kAnimDt);
    REQUIRE(scene->getCurrentTimeCode() == Approx(118.0).margin(0.5));
    driver.clickWidget("PlaybackControls", ">", 0, false, kAnimDt);
    driver.step(6, kAnimDt);
    // With Loop OFF, timeline clamps/stops at 120.0 (does NOT wrap around to 0..10)
    REQUIRE(scene->getCurrentTimeCode() == Approx(120.0).margin(0.1));
    REQUIRE_FALSE(app.isPlaying());

    // Re-enable Loop checkbox via real click -> seek to 118 -> play forward -> wraps cleanly!
    driver.clickWidget("PlaybackControls", "Loop", 0, false, kAnimDt);
    REQUIRE(app.isLoop());
    driver.setSliderByCtrlClick("PlaybackControls", "##FrameSlider", "118.0", kAnimDt);
    driver.clickWidget("PlaybackControls", ">", 0, false, kAnimDt);
    driver.step(6, kAnimDt);
    REQUIRE(app.isPlaying());
    REQUIRE(scene->getCurrentTimeCode() < 20.0);
    driver.clickWidget("PlaybackControls", "||", 0, false, kAnimDt);

    // 6. Skeleton Inspector: CollapsingHeader toggle, joint tree expand/collapse & GPU Compute Skinning checkbox
    REQUIRE(app.loadScene(dataPath("scenes/walk_cycle.usda").string()));
    REQUIRE(scene->getSkeletonCount() >= 1u);
    REQUIRE_FALSE(app.isGpuSkinningEnabled());
    driver.step(2, kAnimDt);

    driver.clickViewCheckbox("Skeleton Inspector", kAnimDt);
    driver.step(2, kAnimDt);
    REQUIRE(app.getUI()->isSkeletonInspectorVisible());

    // Toggle skeleton CollapsingHeader closed & back open via real clicks
    const auto skelHeader = driver.findWidget("Skeleton Inspector", "joints)");
    REQUIRE(skelHeader.has_value());
    REQUIRE(skelHeader->isOpened());
    const std::string skelHeaderLabel = skelHeader->label;

    driver.clickWidget("Skeleton Inspector", skelHeaderLabel, 0, false, kAnimDt);
    const auto skelHeaderClosed = driver.findWidget("Skeleton Inspector", skelHeaderLabel);
    REQUIRE(skelHeaderClosed.has_value());
    REQUIRE_FALSE(skelHeaderClosed->isOpened());

    driver.clickWidget("Skeleton Inspector", skelHeaderLabel, 0, false, kAnimDt);
    const auto skelHeaderOpen = driver.findWidget("Skeleton Inspector", skelHeaderLabel);
    REQUIRE(skelHeaderOpen.has_value());
    REQUIRE(skelHeaderOpen->isOpened());

    // Expand/collapse joint [0] tree node via real tree arrow click!
    const auto joint0 = driver.findWidget("Skeleton Inspector", "[0]");
    REQUIRE(joint0.has_value());
    const bool joint0WasOpen = joint0->isOpened();
    driver.clickTreeArrow("Skeleton Inspector", "[0]", 0, kAnimDt);
    const auto joint0Toggled = driver.findWidget("Skeleton Inspector", "[0]");
    REQUIRE(joint0Toggled.has_value());
    REQUIRE(joint0Toggled->isOpened() == !joint0WasOpen);
    // Restore open
    if (!joint0Toggled->isOpened()) {
        driver.clickTreeArrow("Skeleton Inspector", "[0]", 0, kAnimDt);
    }

    // Toggle GPU Compute Skinning checkbox via real mouse click!
    driver.clickWidget("Skeleton Inspector", "GPU Compute Skinning (+ In-Place BLAS Refit)", 0, false, kAnimDt);
    driver.step(2, kAnimDt);
    REQUIRE(app.isGpuSkinningEnabled());
    REQUIRE_FALSE(scene->getGpuSkinnedMeshes().empty());

    // Advance walk_cycle frames via PlaybackControls >> / slider & verify animated joints + finite HDR!
    if (app.isPlaying()) {
        driver.clickWidget("PlaybackControls", "||", 0, false, kAnimDt);
    }
    std::vector<glm::vec3> jointPositions;
    for (float normT : {0.0f, 0.25f, 0.50f, 0.75f, 1.0f}) {
        driver.dragSliderToNormalized("PlaybackControls", "##FrameSlider", normT, 3, kAnimDt);
        driver.step(2, kAnimDt);

        const auto& inspectors = scene->getSkeletonInspectors();
        REQUIRE_FALSE(inspectors.empty());
        const size_t trackJoint = std::min<size_t>(5u, inspectors[0].animatedWorldTransforms.size() - 1u);
        jointPositions.push_back(glm::vec3(inspectors[0].animatedWorldTransforms[trackJoint][3]));

        uint32_t w = 0, h = 0;
        std::vector<float> hdr;
        REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
        const ImageMetrics m = analyzeHDR(hdr);
        REQUIRE(m.nonFinite == 0u);
        REQUIRE(m.meanLum > 0.005f);
        REQUIRE(ctx->getValidationErrorCount() == 0u);
    }

    float maxJointDisp = 0.0f;
    for (size_t i = 1; i < jointPositions.size(); ++i) {
        maxJointDisp = std::max(maxJointDisp, glm::length(jointPositions[i] - jointPositions[0]));
    }
    REQUIRE(maxJointDisp > 0.02f);
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    driver.detachTracker();
    app.shutdown();
}

// ============================================================================
// Issue #3C: Application Play -> Pause, Discontinuous seekFrame & stepFrames Zero Resting Motion
// ============================================================================

TEST_CASE("GUI usdview 4 (Issue #3C): Play->Pause, seekFrame & stepFrames zero resting motion vectors",
          "[gui][usdview][playback][motion][issue3]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_MotionResting", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
    REQUIRE(app.loadScene(scenePath("04_usd_composition_instancing.usda").string()));

    GuiHumanDriver driver(app);
    constexpr float kAnimDt = 1.0f / 24.0f;

    VulkanContext* ctx = app.getVulkanContext();
    Renderer* ren = app.getRenderer();
    Scene* scene = app.getScene();
    REQUIRE(ctx != nullptr);
    REQUIRE(ren != nullptr);
    REQUIRE(scene != nullptr);

    ren->setDebugView(DebugView::MotionVectors);

    auto measureMaxMotion = [&]() -> float {
        uint32_t w = 0u, h = 0u;
        std::vector<float> hdr;
        REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
        float maxMot = 0.0f;
        uint64_t nonFinite = 0u;
        for (size_t i = 0u; i + 3u < hdr.size(); i += 4u) {
            const float r = hdr[i + 0u];
            const float g = hdr[i + 1u];
            if (!std::isfinite(r) || !std::isfinite(g)) {
                ++nonFinite;
            } else {
                maxMot = std::max({maxMot, r, g});
            }
        }
        REQUIRE(nonFinite == 0u);
        return maxMot;
    };

    auto requireAllInstancesAtRest = [&]() {
        for (const auto& inst : scene->getInstances()) {
            for (int c = 0; c < 4; ++c) {
                for (int r = 0; r < 4; ++r) {
                    REQUIRE(inst.prevTransform[c][r] == Approx(inst.transform[c][r]).margin(1e-5f));
                }
            }
        }
    };

    // 1. Play forward several frames -> animated Spinner/OrbitRig MUST emit visible motion vectors!
    app.seekFrame(10.0);
    driver.step(2, kAnimDt);
    app.setPlaying(true);
    driver.step(4, kAnimDt);
    const float playingMaxMot = measureMaxMotion();
    SPDLOG_INFO("GUI Issue #3C MotionVectors: playingMax={:.4f}", playingMaxMot);
    REQUIRE(playingMaxMot > 0.015f);

    // 2. Pause -> very first paused frame MUST flush GPU + CPU resting motion vectors to zero!
    app.setPlaying(false);
    driver.step(1, kAnimDt);
    const float paused1MaxMot = measureMaxMotion();
    SPDLOG_INFO("GUI Issue #3C MotionVectors: pausedFrame1Max={:.6f}", paused1MaxMot);
    REQUIRE(paused1MaxMot < 1e-3f);
    requireAllInstancesAtRest();

    driver.step(1, kAnimDt);
    REQUIRE(measureMaxMotion() < 1e-3f);

    // 3. Discontinuous timeline jump (seekFrame +65 frames) -> ZERO teleport velocity spike!
    app.seekFrame(80.0);
    driver.step(1, kAnimDt);
    const float seekMaxMot = measureMaxMotion();
    SPDLOG_INFO("GUI Issue #3C MotionVectors: seekFrame80Max={:.6f}", seekMaxMot);
    REQUIRE(seekMaxMot < 1e-3f);
    requireAllInstancesAtRest();

    // 4. Discontinuous stepFrames(+5) while paused -> ZERO step velocity spike!
    app.stepFrames(5);
    driver.step(1, kAnimDt);
    const float stepMaxMot = measureMaxMotion();
    SPDLOG_INFO("GUI Issue #3C MotionVectors: stepFrames5Max={:.6f}", stepMaxMot);
    REQUIRE(stepMaxMot < 1e-3f);
    requireAllInstancesAtRest();

    // 5. Continuous playback wrapping end -> start (loop discontinuity) -> ZERO wrap-around teleport spike!
    app.setLoop(true);
    app.seekFrame(119.5);
    driver.step(1, kAnimDt);
    app.setPlaying(true);
    driver.step(1, kAnimDt); // Wraps 119.5 + 1.0 -> ~0.5
    REQUIRE(scene->getCurrentTimeCode() < 5.0);
    const float wrapMaxMot = measureMaxMotion();
    SPDLOG_INFO("GUI Issue #3C MotionVectors: loopWrapMax={:.6f}", wrapMaxMot);
    REQUIRE(wrapMaxMot < 1e-3f);
    requireAllInstancesAtRest();
    // Next continuous playback frame after wrap MUST resume normal non-zero motion!
    driver.step(2, kAnimDt);
    REQUIRE(measureMaxMotion() > 0.015f);
    app.setPlaying(false);

    REQUIRE(ctx->getValidationErrorCount() == 0u);

    driver.detachTracker();
    app.shutdown();
}
