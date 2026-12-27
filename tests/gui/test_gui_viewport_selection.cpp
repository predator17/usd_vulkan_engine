#include "gui/gui_test_harness.hpp"

using Catch::Approx;
using namespace usd_vk;
using namespace usd_vk::gui_test;

namespace {

bool findPrimCenterScreen(const GuiHumanDriver& driver,
                          const Scene& scene,
                          const std::string& primPath,
                          float& outX,
                          float& outY) {
    for (const auto& inst : scene.getInstances()) {
        if (inst.visible && Scene::canonicalPrimPath(inst) == primPath && inst.worldBounds.isValid()) {
            if (driver.projectWorldToScreen(inst.worldBounds.getCenter(), outX, outY)) {
                return true;
            }
        }
    }
    for (const auto& node : scene.getHierarchy()) {
        if (node.primPath == primPath && node.worldBounds.isValid()) {
            if (driver.projectWorldToScreen(node.worldBounds.getCenter(), outX, outY)) {
                return true;
            }
        }
    }
    return false;
}

bool isPointOverAnyImGuiWindow(float x, float y) {
    ::ImGuiContext* g = ImGui::GetCurrentContext();
    if (!g) {
        return false;
    }
    const ImVec2 pt(x, y);
    for (int i = 0; i < g->Windows.Size; ++i) {
        ImGuiWindow* w = g->Windows[i];
        if (w && w->Active && !w->Hidden && w->Rect().Contains(pt)) {
            return true;
        }
    }
    return false;
}

} // namespace

// ============================================================================
// Viewport Selection 1: Plain LMB Pick, Visual Highlight vs Zero HDR Contamination,
// Empty-Space Clear, Shift+LMB Add + Union F Frame, Ctrl+LMB Toggle
// ============================================================================

TEST_CASE("GUI Selection 1: Viewport LMB Pick, Outline vs Clean HDR, Shift+LMB Union Frame & Ctrl+LMB Toggle",
          "[gui][selection][viewport][picking]") {
    Application app;
    app.setInitialUiPanels(/*stats=*/false, /*gi=*/false, /*outliner=*/false,
                           /*skeleton=*/false, /*profiler=*/false);
    INIT_APP_OR_SKIP(app, "GUI_Test_ViewportSelection1", kGuiWidth, kGuiHeight,
                     /*validation=*/true, /*headless=*/true);
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));

    GuiHumanDriver driver(app);
    driver.step(6);

    Scene* scene       = app.getScene();
    Camera* cam        = app.getCamera();
    Renderer* ren      = app.getRenderer();
    VulkanContext* ctx = app.getVulkanContext();
    REQUIRE(scene != nullptr);
    REQUIRE(cam != nullptr);
    REQUIRE(ren != nullptr);
    REQUIRE(ctx != nullptr);

    float tallX = 0.0f, tallY = 0.0f;
    float shortX = 0.0f, shortY = 0.0f;
    REQUIRE(findPrimCenterScreen(driver, *scene, "/World/Geometry/TallBox", tallX, tallY));
    REQUIRE(findPrimCenterScreen(driver, *scene, "/World/Geometry/ShortBox", shortX, shortY));
    REQUIRE_FALSE(isPointOverAnyImGuiWindow(tallX, tallY));
    REQUIRE_FALSE(isPointOverAnyImGuiWindow(shortX, shortY));

    // 1. Plain LMB click picks TallBox via async GPU G-Buffer pick + CommandRegistry!
    REQUIRE(app.getSelection().empty());
    driver.clickViewportAt(tallX, tallY, /*mods=*/0, /*resolveFrames=*/4);

    REQUIRE(app.getSelection().size() == 1u);
    REQUIRE(app.getSelectedPrimPath() == "/World/Geometry/TallBox");
    REQUIRE(app.getUI()->getSelectedPrimPath() == "/World/Geometry/TallBox");

    // 2. Verify selection outline renders visibly in captureCompositeRGBA8() while captureLinearHDR()
    //    has ZERO outline contamination!
    uint32_t w = 0, h = 0;
    std::vector<float> hdrWithOutline;
    std::vector<uint8_t> compWithOutline;
    REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdrWithOutline));
    REQUIRE(ren->captureCompositeRGBA8(*ctx, w, h, compWithOutline));
    REQUIRE(analyzeHDR(hdrWithOutline).nonFinite == 0u);

    // Toggle View -> Selection Outline OFF via real menu checkbox
    driver.clickViewCheckbox("Selection Outline");
    REQUIRE_FALSE(app.isSelectionOutlineEnabled());
    REQUIRE_FALSE(ren->isSelectionOutlineEnabled());

    // Capture immediately after toggling outline OFF (re-renders composite on same HDR target)
    std::vector<float> hdrNoOutline;
    std::vector<uint8_t> compNoOutline;
    REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdrNoOutline));
    REQUIRE(ren->captureCompositeRGBA8(*ctx, w, h, compNoOutline));

    const float outlineVisualDiff = meanAbsDiffRGBA8(compWithOutline, compNoOutline);
    SPDLOG_INFO("GUI Selection 1: TallBox outline composite diff = {:.5f}", outlineVisualDiff);
    REQUIRE(outlineVisualDiff > 0.0005f);

    // Re-enable Selection Outline via real menu checkbox
    driver.clickViewCheckbox("Selection Outline");
    REQUIRE(app.isSelectionOutlineEnabled());
    REQUIRE(ren->isSelectionOutlineEnabled());
    driver.step(2);

    // Compare captureLinearHDR on the exact same rendered frame before/after clearing selection
    // (captureLinearHDR reads pre-tonemap HDR output, so outline must never touch it!)
    std::vector<float> hdrBeforeClear;
    REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdrBeforeClear));
    ren->setSelectionOutlineEnabled(false);
    std::vector<float> hdrAfterToggleOff;
    REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdrAfterToggleOff));
    REQUIRE(meanAbsDiffHDR(hdrBeforeClear, hdrAfterToggleOff) == 0.0f);
    ren->setSelectionOutlineEnabled(true);

    // 3. Shift+LMB multi-select adds ShortBox -> union F frames exact union Bounds(TallBox U ShortBox)
    driver.clickViewportAt(shortX, shortY, GLFW_MOD_SHIFT, /*resolveFrames=*/4);
    REQUIRE(app.getSelection().size() == 2u);
    REQUIRE(app.getSelection().contains("/World/Geometry/TallBox"));
    REQUIRE(app.getSelection().contains("/World/Geometry/ShortBox"));
    REQUIRE(app.getSelectedPrimPath() == "/World/Geometry/ShortBox");

    const Bounds unionBounds = scene->computeSelectionBounds(app.getSelection());
    REQUIRE(unionBounds.isValid());
    const glm::vec3 unionCenter = unionBounds.getCenter();

    // Pan camera away, press 'F' -> frames exact union bounds of TallBox U ShortBox!
    driver.performViewportDrag(GLFW_MOUSE_BUTTON_MIDDLE, GLFW_MOD_ALT,
                               760.0, 360.0, +200.0, +120.0, 3, ViewportDragMode::Track);
    driver.moveCursorToOpenViewport();
    driver.pressKey(GLFW_KEY_F);
    REQUIRE(cam->getTarget().x == Approx(unionCenter.x).margin(5e-3f));
    REQUIRE(cam->getTarget().y == Approx(unionCenter.y).margin(5e-3f));
    REQUIRE(cam->getTarget().z == Approx(unionCenter.z).margin(5e-3f));

    // 4. Restore authored camera and Ctrl+LMB toggle off TallBox -> leaves only ShortBox!
    driver.pressKey(GLFW_KEY_HOME);
    driver.step(3);
    REQUIRE(findPrimCenterScreen(driver, *scene, "/World/Geometry/TallBox", tallX, tallY));
    driver.clickViewportAt(tallX, tallY, GLFW_MOD_CONTROL, /*resolveFrames=*/4);
    REQUIRE(app.getSelection().size() == 1u);
    REQUIRE_FALSE(app.getSelection().contains("/World/Geometry/TallBox"));
    REQUIRE(app.getSelection().contains("/World/Geometry/ShortBox"));
    REQUIRE(app.getSelectedPrimPath() == "/World/Geometry/ShortBox");

    // 5. Empty background click clears selection!
    // Dolly out slightly via Alt+RMB so the upper-right viewport corner is guaranteed open sky
    driver.performViewportDrag(GLFW_MOUSE_BUTTON_RIGHT, GLFW_MOD_ALT,
                               760.0, 360.0, -320.0, 0.0, 4, ViewportDragMode::Dolly);
    driver.step(3);
    const float skyX = 1230.0f;
    const float skyY = 80.0f;
    REQUIRE_FALSE(isPointOverAnyImGuiWindow(skyX, skyY));
    driver.clickViewportAt(skyX, skyY, /*mods=*/0, /*resolveFrames=*/4);
    REQUIRE(app.getSelection().empty());

    REQUIRE(ctx->getValidationErrorCount() == 0u);
    driver.detachTracker();
    app.shutdown();
}

// ============================================================================
// Viewport Selection 2: Marquee Drag, Esc Mid-Drag Cancel, Non-Quitting Layered Esc,
// Q Tool Hook & Outliner Auto-Expand of Collapsed Branch
// ============================================================================

TEST_CASE("GUI Selection 2: Marquee Box Select, Esc Mid-Drag Cancel, Layered Esc & Outliner Auto-Expand",
          "[gui][selection][marquee][escape][outliner]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_ViewportSelection2", kGuiWidth, kGuiHeight,
                     /*validation=*/true, /*headless=*/true);
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));

    GuiHumanDriver driver(app);
    driver.step(6);

    Scene* scene       = app.getScene();
    Camera* cam        = app.getCamera();
    VulkanContext* ctx = app.getVulkanContext();

    // Open Scene Outliner and ensure Geometry is collapsed (TallBox NOT visible)
    driver.clickViewCheckbox("Scene Outliner");
    driver.step(2);
    REQUIRE(app.getUI()->isSceneOutlinerVisible());
    if (driver.findWidget("Scene Outliner", "TallBox").has_value()) {
        driver.clickTreeArrow("Scene Outliner", "Geometry");
        driver.waitPastDoubleClickWindow();
    }
    REQUIRE_FALSE(driver.findWidget("Scene Outliner", "TallBox").has_value());

    float tallX = 0.0f, tallY = 0.0f;
    float shortX = 0.0f, shortY = 0.0f;
    REQUIRE(findPrimCenterScreen(driver, *scene, "/World/Geometry/TallBox", tallX, tallY));
    REQUIRE(findPrimCenterScreen(driver, *scene, "/World/Geometry/ShortBox", shortX, shortY));

    // 1. Plain LMB marquee drag across TallBox & ShortBox selects both WITHOUT moving camera!
    const float minX = std::min(tallX, shortX) - 35.0f;
    const float maxX = std::max(tallX, shortX) + 35.0f;
    const float minY = std::min(tallY, shortY) - 35.0f;
    const float maxY = std::max(tallY, shortY) + 35.0f;
    REQUIRE_FALSE(isPointOverAnyImGuiWindow(minX, minY));

    const glm::vec3 camPosBeforeMarquee = cam->getPosition();
    driver.marqueeViewportDrag(minX, minY, maxX, maxY, /*mods=*/0, /*steps=*/6, /*resolveFrames=*/4);

    REQUIRE(cam->getPosition() == camPosBeforeMarquee);
    REQUIRE(app.getSelection().size() >= 2u);
    REQUIRE(app.getSelection().contains("/World/Geometry/TallBox"));
    REQUIRE(app.getSelection().contains("/World/Geometry/ShortBox"));
    // Outliner auto-expanded Geometry because selection came from viewport marquee!
    REQUIRE(driver.findWidget("Scene Outliner", "TallBox").has_value());

    // 2. Esc mid-drag cancels active marquee without changing selection and without quitting!
    const SelectionSet selBeforeCancel = app.getSelection();
    driver.moveCursor(minX, minY, 1);
    app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
    driver.step(1);
    driver.moveCursor(maxX, maxY, 2);
    REQUIRE(app.isMarqueeActive());
    REQUIRE(app.getActiveDragMode() == ViewportDragMode::Marquee);
    REQUIRE(app.getUI()->getMarqueeOverlay().active);

    driver.pressKey(GLFW_KEY_ESCAPE);
    REQUIRE_FALSE(app.isMarqueeActive());
    REQUIRE(app.getActiveDragMode() == ViewportDragMode::None);
    REQUIRE_FALSE(app.getUI()->getMarqueeOverlay().active);
    REQUIRE(app.getSelection() == selBeforeCancel);
    REQUIRE(app.isRunning());

    // Releasing LMB after Esc cancel must NOT emit a stray pick or marquee!
    app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
    driver.step(4);
    REQUIRE(app.getSelection() == selBeforeCancel);

    // 3. Layered Esc: clears non-empty selection, and second Esc on empty selection NEVER quits!
    driver.pressKey(GLFW_KEY_ESCAPE);
    REQUIRE(app.getSelection().empty());
    REQUIRE(app.isRunning());

    driver.pressKey(GLFW_KEY_ESCAPE);
    REQUIRE(app.isRunning());
    REQUIRE(glfwWindowShouldClose(app.getWindow()) == GLFW_FALSE);

    // 4. Collapse Geometry explicitly, then single viewport click on TallBox -> auto-expands Geometry!
    driver.clickTreeArrow("Scene Outliner", "Geometry");
    driver.waitPastDoubleClickWindow();
    REQUIRE_FALSE(driver.findWidget("Scene Outliner", "TallBox").has_value());

    driver.clickViewportAt(tallX, tallY, /*mods=*/0, /*resolveFrames=*/4);
    REQUIRE(app.getSelectedPrimPath() == "/World/Geometry/TallBox");
    REQUIRE(driver.findWidget("Scene Outliner", "TallBox").has_value());

    // 5. Q hotkey activates Select tool without quitting
    driver.moveCursorToOpenViewport();
    driver.pressKey(GLFW_KEY_Q);
    REQUIRE(app.getActiveTool() == ViewportTool::Select);
    REQUIRE(app.isRunning());

    REQUIRE(ctx->getValidationErrorCount() == 0u);
    driver.detachTracker();
    app.shutdown();
}

// ============================================================================
// Viewport Selection 3: PointInstancer Sub-Instance Picking, [#idx] Badge & Single-Instance Framing
// ============================================================================

TEST_CASE("GUI Selection 3: PointInstancer Sub-Instance Picking, [#idx] Outliner Badge & Individual Frame (F)",
          "[gui][selection][pointinstancer]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_PointInstancerSelection", kGuiWidth, kGuiHeight,
                     /*validation=*/true, /*headless=*/true);
    REQUIRE(app.loadScene(scenePath("04_usd_composition_instancing.usda").string()));
    app.setPlaying(false);

    GuiHumanDriver driver(app);
    driver.step(6);

    Scene* scene       = app.getScene();
    Camera* cam        = app.getCamera();
    VulkanContext* ctx = app.getVulkanContext();

    // Open Scene Outliner so bidirectional PointInstancer badge sync is live
    driver.clickViewCheckbox("Scene Outliner");
    driver.step(2);
    REQUIRE(app.getUI()->isSceneOutlinerVisible());

    // Locate the front-most clearly visible PointInstancer element in /World/InstancedField outside any ImGui panel
    int32_t targetPointIdx = -1;
    float bestCenterZ = -1e9f;
    float pickX = 0.0f, pickY = 0.0f;
    for (const auto& inst : scene->getInstances()) {
        if (!inst.visible || !inst.isPointInstance || inst.instanceIndex < 0) {
            continue;
        }
        if (Scene::canonicalPrimPath(inst) != "/World/InstancedField" || !inst.worldBounds.isValid()) {
            continue;
        }
        float sx = 0.0f, sy = 0.0f;
        if (!driver.projectWorldToScreen(inst.worldBounds.getCenter(), sx, sy)) {
            continue;
        }
        // Stay away from Stats/Outliner on left (x < 360) and PlaybackControls at bottom (y > 600)
        if (sx < 400.0f || sx > 1200.0f || sy < 60.0f || sy > 590.0f) {
            continue;
        }
        if (isPointOverAnyImGuiWindow(sx, sy)) {
            continue;
        }
        const float cz = inst.worldBounds.getCenter().z;
        if (cz > bestCenterZ) {
            bestCenterZ = cz;
            targetPointIdx = inst.instanceIndex;
            pickX = sx;
            pickY = sy;
        }
    }
    REQUIRE(targetPointIdx >= 0);

    // Click the PointInstancer sub-instance in the viewport!
    driver.clickViewportAt(pickX, pickY, /*mods=*/0, /*resolveFrames=*/4);

    REQUIRE(app.getSelection().size() == 1u);
    const SelectionItem* primary = app.getSelection().primary();
    REQUIRE(primary != nullptr);
    REQUIRE(primary->primPath == "/World/InstancedField");
    REQUIRE(primary->isPointInstance());
    REQUIRE(primary->pointInstanceIndex >= 0);

    const int32_t pickedIdx = primary->pointInstanceIndex;
    const std::string expectedBadge = "[#" + std::to_string(pickedIdx) + "]";
    const PrimSelectionSummary summary = app.getSelection().getPrimSummary("/World/InstancedField");
    REQUIRE(summary.pointInstanceCount == 1u);
    REQUIRE(summary.primaryPointInstanceIndex == pickedIdx);
    REQUIRE(ImGuiUI::formatPrimBadge(summary) == expectedBadge);
    REQUIRE(app.getUI()->formatSelectionSummary().find(expectedBadge) != std::string::npos);

    // Verify F frames THAT individual sub-instance's bounds, NOT the entire 10x10 PointInstancer field!
    const Bounds singleInstBounds = scene->computeSelectionBounds(app.getSelection());
    SelectionSet wholeFieldSel;
    wholeFieldSel.setSingle("/World/InstancedField", -1);
    const Bounds wholeFieldBounds = scene->computeSelectionBounds(wholeFieldSel);
    REQUIRE(singleInstBounds.isValid());
    REQUIRE(wholeFieldBounds.isValid());
    REQUIRE(glm::length(singleInstBounds.getSize()) < glm::length(wholeFieldBounds.getSize()) * 0.25f);

    driver.moveCursorToOpenViewport();
    driver.pressKey(GLFW_KEY_F);
    const glm::vec3 singleCenter = singleInstBounds.getCenter();
    REQUIRE(cam->getTarget().x == Approx(singleCenter.x).margin(1e-2f));
    REQUIRE(cam->getTarget().y == Approx(singleCenter.y).margin(1e-2f));
    REQUIRE(cam->getTarget().z == Approx(singleCenter.z).margin(1e-2f));
    REQUIRE(cam->getRadius() < glm::length(wholeFieldBounds.getSize()) * 0.5f);

    REQUIRE(ctx->getValidationErrorCount() == 0u);
    driver.detachTracker();
    app.shutdown();
}

// ============================================================================
// Viewport Selection 4: Outliner Shift/Ctrl Multi-Select, Undo/Redo (Ctrl+Z / Ctrl+Shift+Z /
// Ctrl+Y / Edit Menu), Wireframe Mode Picking & Glass Depth-Layer Cycling
// ============================================================================

TEST_CASE("GUI Selection 4: Outliner Multi-Select, Undo/Redo, Wireframe Pick & Glass Depth-Layer Cycling",
          "[gui][selection][undo][wireframe][depthcycle]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_Selection4", kGuiWidth, kGuiHeight,
                     /*validation=*/true, /*headless=*/true);
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));

    GuiHumanDriver driver(app);
    driver.step(6);

    Scene* scene       = app.getScene();
    Renderer* ren      = app.getRenderer();
    VulkanContext* ctx = app.getVulkanContext();

    // Part A: Outliner Shift+Click & Ctrl+Click multi-select + Undo/Redo (hotkeys & Edit menu)
    driver.clickViewCheckbox("Scene Outliner");
    driver.step(2);
    if (!driver.findWidget("Scene Outliner", "TallBox").has_value()) {
        driver.clickTreeArrow("Scene Outliner", "Geometry");
        driver.waitPastDoubleClickWindow();
    }

    driver.clickTreeLabel("Scene Outliner", "TallBox");
    driver.step(1);
    REQUIRE(app.getSelection().size() == 1u);
    REQUIRE(app.getSelectedPrimPath() == "/World/Geometry/TallBox");

    // Shift+Click ShortBox -> adds ShortBox to selection!
    driver.clickTreeLabelWithMods("Scene Outliner", "ShortBox", GLFW_MOD_SHIFT);
    driver.step(1);
    REQUIRE(app.getSelection().size() == 2u);
    REQUIRE(app.getSelection().contains("/World/Geometry/TallBox"));
    REQUIRE(app.getSelection().contains("/World/Geometry/ShortBox"));
    REQUIRE(app.getSelectedPrimPath() == "/World/Geometry/ShortBox");

    // Ctrl+Click TallBox -> toggles TallBox OFF!
    driver.clickTreeLabelWithMods("Scene Outliner", "TallBox", GLFW_MOD_CONTROL);
    driver.step(1);
    REQUIRE(app.getSelection().size() == 1u);
    REQUIRE_FALSE(app.getSelection().contains("/World/Geometry/TallBox"));
    REQUIRE(app.getSelection().contains("/World/Geometry/ShortBox"));

    // Ctrl+Z -> undoes toggle (back to TallBox + ShortBox)
    driver.moveCursorToOpenViewport();
    driver.pressKey(GLFW_KEY_Z, GLFW_MOD_CONTROL);
    REQUIRE(app.getSelection().size() == 2u);
    REQUIRE(app.getSelection().contains("/World/Geometry/TallBox"));
    REQUIRE(app.getSelection().contains("/World/Geometry/ShortBox"));

    // Ctrl+Z -> undoes Shift+Add (back to TallBox only)
    driver.pressKey(GLFW_KEY_Z, GLFW_MOD_CONTROL);
    REQUIRE(app.getSelection().size() == 1u);
    REQUIRE(app.getSelectedPrimPath() == "/World/Geometry/TallBox");

    // Ctrl+Shift+Z -> redoes Shift+Add (back to TallBox + ShortBox)
    driver.pressKey(GLFW_KEY_Z, GLFW_MOD_CONTROL | GLFW_MOD_SHIFT);
    REQUIRE(app.getSelection().size() == 2u);

    // Ctrl+Z then Ctrl+Y -> Undo & Redo via Ctrl+Y alias
    driver.pressKey(GLFW_KEY_Z, GLFW_MOD_CONTROL);
    REQUIRE(app.getSelection().size() == 1u);
    driver.pressKey(GLFW_KEY_Y, GLFW_MOD_CONTROL);
    REQUIRE(app.getSelection().size() == 2u);

    // Edit -> Undo & Edit -> Redo via real Main Menu Bar!
    driver.openMenuPath({"Edit", "Undo"});
    driver.step(1);
    REQUIRE(app.getSelection().size() == 1u);
    driver.openMenuPath({"Edit", "Redo"});
    driver.step(1);
    REQUIRE(app.getSelection().size() == 2u);

    // Edit -> Clear Selection via real Main Menu Bar clears both prims, disabled when empty,
    // and Ctrl+Z restores full 2-prim selection through CommandHistory!
    driver.openMenuPath({"Edit", "Clear Selection"});
    driver.step(1);
    REQUIRE(app.getSelection().empty());
    REQUIRE(GuiCoverageLedger::instance().hasMenuItem("Edit > Clear Selection"));
    {
        driver.dismissAllPopups();
        const auto beforeEdit = GuiHumanDriver::collectActivePopups();
        const auto editMenu = driver.findWidget("##MainMenuBar", "Edit", 0, false);
        REQUIRE(editMenu.has_value());
        driver.clickAt(editMenu->safeClickCenter().x, editMenu->safeClickCenter().y);
        ImGuiWindow* editPopup = GuiHumanDriver::findNewPopup(beforeEdit);
        for (int wait = 0; wait < 3 && editPopup == nullptr; ++wait) {
            driver.step(1);
            editPopup = GuiHumanDriver::findNewPopup(beforeEdit);
        }
        REQUIRE(editPopup != nullptr);
        const auto clearMenuItem = driver.findWidget(editPopup->Name, "Clear Selection", 0, false);
        REQUIRE(clearMenuItem.has_value());
        REQUIRE(clearMenuItem->isDisabled());
        driver.dismissAllPopups();
    }
    driver.moveCursorToOpenViewport();
    driver.pressKey(GLFW_KEY_Z, GLFW_MOD_CONTROL);
    REQUIRE(app.getSelection().size() == 2u);
    REQUIRE(app.getSelection().contains("/World/Geometry/TallBox"));
    REQUIRE(app.getSelection().contains("/World/Geometry/ShortBox"));

    // Outliner "Clear" SmallButton clears selection, and Ctrl+Z restores it!
    driver.clickWidget("Scene Outliner", "Clear");
    driver.step(1);
    REQUIRE(app.getSelection().empty());
    driver.moveCursorToOpenViewport();
    driver.pressKey(GLFW_KEY_Z, GLFW_MOD_CONTROL);
    REQUIRE(app.getSelection().size() == 2u);

    // Part B: Wireframe mode click picking & highlighting
    driver.clickViewCheckbox("Scene Outliner"); // hide outliner for clean viewport
    driver.clickViewCheckbox("Show Stats");     // hide stats for clean viewport
    driver.openMenuPath({"View", "Render Mode", "Wireframe"});
    driver.step(3);
    REQUIRE(ren->isWireframeMode());

    driver.moveCursorToOpenViewport();
    driver.pressKey(GLFW_KEY_ESCAPE);
    REQUIRE(app.getSelection().empty());
    driver.step(2);

    uint32_t w = 0, h = 0;
    std::vector<uint8_t> wfClean;
    REQUIRE(ren->captureCompositeRGBA8(*ctx, w, h, wfClean));

    float tallX = 0.0f, tallY = 0.0f;
    REQUIRE(findPrimCenterScreen(driver, *scene, "/World/Geometry/TallBox", tallX, tallY));
    driver.clickViewportAt(tallX, tallY, /*mods=*/0, /*resolveFrames=*/4);
    REQUIRE(app.getSelectedPrimPath() == "/World/Geometry/TallBox");

    std::vector<uint8_t> wfSelected;
    REQUIRE(ren->captureCompositeRGBA8(*ctx, w, h, wfSelected));
    const float wfDiff = meanAbsDiffRGBA8(wfClean, wfSelected);
    SPDLOG_INFO("GUI Selection 4: Wireframe TallBox highlight diff = {:.5f}", wfDiff);
    REQUIRE(wfDiff > 0.0002f);

    // Return to Lumen GI
    driver.openMenuPath({"View", "Render Mode", "Lumen GI (Hybrid RT)"});
    driver.step(4);

    // Part C: Repeated-click depth-layer cycling through glass sphere -> backdrop -> wrap back to glass!
    //         Also verifies Outliner auto-expands AND scrolls to deep prim in a 50+ prim hierarchy!
    REQUIRE(app.loadScene(scenePath("02_openpbr_calibration_matrix.usda").string()));
    driver.step(6);

    // Open Scene Outliner, verify scroll starts at top, and ensure Backdrop is collapsed
    driver.clickViewCheckbox("Scene Outliner");
    driver.step(2);
    REQUIRE(app.getUI()->isSceneOutlinerVisible());

    // Row 3 in Scene 02 is transmissive glass spheres in front of /World/Backdrop/CheckerBackdrop
    float glassX = 0.0f, glassY = 0.0f;
    REQUIRE(findPrimCenterScreen(driver, *scene, "/World/MatrixSpheres/Sphere_R3_C2", glassX, glassY));
    REQUIRE_FALSE(isPointOverAnyImGuiWindow(glassX, glassY));

    // Click 1: front-most glass sphere (expands MatrixSpheres & scrolls Outliner tree child down while pinning header!)
    driver.clickViewportAt(glassX, glassY, /*mods=*/0, /*resolveFrames=*/4);
    REQUIRE(app.getSelection().size() == 1u);
    REQUIRE(app.getSelectedPrimPath() == "/World/MatrixSpheres/Sphere_R3_C2");
    const auto sphereRow = driver.findWidget("Scene Outliner", "Sphere_R3_C2");
    REQUIRE(sphereRow.has_value());
    {
        ImGuiWindow* treeWin = ImGui::FindWindowByName(sphereRow->windowName.c_str());
        REQUIRE(treeWin != nullptr);
        REQUIRE(treeWin->Scroll.y > 10.0f);

        // Verify the Scene Outliner root header (Frame (F) / Clear / summary) remains pinned at top!
        ImGuiWindow* outlinerWin = ImGui::FindWindowByName("Scene Outliner");
        REQUIRE(outlinerWin != nullptr);
        REQUIRE(outlinerWin->Scroll.y == Approx(0.0f));
        const auto frameBtn = driver.findWidget("Scene Outliner", "Frame (F)");
        REQUIRE(frameBtn.has_value());
        REQUIRE(frameBtn->rectNav.Min.y >= outlinerWin->InnerClipRect.Min.y - 1.0f);
        REQUIRE(frameBtn->rectNav.Max.y <= outlinerWin->InnerClipRect.Max.y + 1.0f);
    }

    // Wait past double-click window, then Click 2 at exact same pixel -> cycles deeper through glass!
    driver.waitPastDoubleClickWindow();
    driver.clickViewportAt(glassX, glassY, /*mods=*/0, /*resolveFrames=*/4);
    REQUIRE(app.getSelection().size() == 1u);
    const std::string secondLayerPrim = app.getSelectedPrimPath();
    SPDLOG_INFO("GUI Selection 4: Depth-cycle click 1 = Sphere_R3_C2 -> click 2 = {}", secondLayerPrim);
    REQUIRE(secondLayerPrim != "/World/MatrixSpheres/Sphere_R3_C2");
    REQUIRE(secondLayerPrim == "/World/Backdrop/CheckerBackdrop");
    REQUIRE(driver.findWidget("Scene Outliner", "CheckerBackdrop").has_value());

    // Click 3 at exact same pixel -> no deeper hit behind backdrop -> wraps cleanly back to front glass!
    driver.waitPastDoubleClickWindow();
    driver.clickViewportAt(glassX, glassY, /*mods=*/0, /*resolveFrames=*/4);
    REQUIRE(app.getSelection().size() == 1u);
    REQUIRE(app.getSelectedPrimPath() == "/World/MatrixSpheres/Sphere_R3_C2");

    REQUIRE(ctx->getValidationErrorCount() == 0u);
    driver.detachTracker();
    app.shutdown();
}
