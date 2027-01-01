#include "app/cli_options.hpp"
#include "gui/gui_test_harness.hpp"

#include <stb_image.h>

#include <atomic>

using Catch::Approx;
using namespace usd_vk;
using namespace usd_vk::gui_test;

// ============================================================================
// File Loader (File -> Open..., Ctrl+O, InputText, RecentFiles, Load/Cancel)
// & Real ImGuiFileDialog Browse / Select / Cancel / OK / Parent-Close Cleanup
// ============================================================================

TEST_CASE("GUI Dialogs 1: File Loader Menu/Ctrl+O, InputText, RecentFiles, Load/Cancel & Real ImGuiFileDialog",
          "[gui][dialogs][fileloader][igfd]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_Dialogs", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
    const std::string scene01 = scenePath("01_cornell_box_gi.usda").string();
    const std::string scene04 = scenePath("04_usd_composition_instancing.usda").string();
    REQUIRE(app.loadScene(scene01));

    GuiHumanDriver driver(app);
    driver.step(4);

    VulkanContext* ctx = app.getVulkanContext();
    Renderer* ren = app.getRenderer();
    const std::string kLoaderWin = "Open USD / MaterialX File";

    // 1. Open File Loader via REAL File -> Open USD / MaterialX... menu item, then close via Cancel
    REQUIRE_FALSE(app.getUI()->isFileLoaderVisible());
    driver.openMenuPath({"File", "Open USD / MaterialX..."});
    driver.step(1);
    REQUIRE(app.getUI()->isFileLoaderVisible());

    driver.clickWidget(kLoaderWin, "Cancel");
    driver.step(1);
    REQUIRE_FALSE(app.getUI()->isFileLoaderVisible());

    // 2. Open File Loader via Ctrl+O hotkey
    driver.moveCursorToOpenViewport();
    driver.pressKey(GLFW_KEY_O, GLFW_MOD_CONTROL);
    REQUIRE(app.getUI()->isFileLoaderVisible());

    // 3. Empty path guard: clear ##FilePath and click Load -> stays open, no crash
    driver.typeIntoInputText(kLoaderWin, "##FilePath", "", /*pressEnter=*/false);
    driver.clickWidget(kLoaderWin, "Load");
    driver.step(1);
    REQUIRE(app.getUI()->isFileLoaderVisible());

    // 4. Invalid path typed via simulateTextInput -> Load closes loader and fails gracefully!
    driver.typeIntoInputText(kLoaderWin, "##FilePath", "nonexistent_scene_gui_test_999.usda");
    driver.clickWidget(kLoaderWin, "Load");
    driver.step(2);
    REQUIRE_FALSE(app.getUI()->isFileLoaderVisible());
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    // 5. Real valid scene path typed via simulateTextInput -> Load actually loads Scene 04!
    driver.pressKey(GLFW_KEY_O, GLFW_MOD_CONTROL);
    REQUIRE(app.getUI()->isFileLoaderVisible());
    driver.typeIntoInputText(kLoaderWin, "##FilePath", scene04);
    driver.clickWidget(kLoaderWin, "Load");
    driver.step(4);
    REQUIRE_FALSE(app.getUI()->isFileLoaderVisible());
    REQUIRE(app.getScene()->getInstanceCount() >= 110u);
    {
        uint32_t w = 0, h = 0;
        std::vector<float> hdr;
        REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
        const ImageMetrics m = analyzeHDR(hdr);
        REQUIRE(m.nonFinite == 0u);
        REQUIRE(m.meanLum > 0.01f);
    }

    // 6. Bidirectional Open USD / MaterialX File -> Recent Files selectable switching (scene04 <-> scene01)
    driver.pressKey(GLFW_KEY_O, GLFW_MOD_CONTROL);
    REQUIRE(app.getUI()->isFileLoaderVisible());
    {
        const auto rec04 = driver.findWidget(kLoaderWin, scene04, 0, /*allowRootWindowMatch=*/true);
        const auto rec01 = driver.findWidget(kLoaderWin, scene01, 0, /*allowRootWindowMatch=*/true);
        REQUIRE(rec04.has_value());
        REQUIRE(rec01.has_value());
        REQUIRE(rec04->windowName.find("RecentFiles") != std::string::npos);
        REQUIRE(rec01->windowName.find("RecentFiles") != std::string::npos);
    }
    driver.clickSelectable(kLoaderWin, scene01, 0, /*allowRootWindowMatch=*/true);
    driver.step(1);
    // Selecting a recent item populates ##FilePath without dismissing dialog until Load is clicked
    REQUIRE(app.getUI()->isFileLoaderVisible());
    REQUIRE(GuiCoverageLedger::instance().hasSelectableContaining("RecentFiles::"));
    driver.clickWidget(kLoaderWin, "Load");
    driver.step(4);
    REQUIRE_FALSE(app.getUI()->isFileLoaderVisible());
    REQUIRE(app.getUI()->getCurrentFile() == scene01);
    REQUIRE(app.getScene()->getInstanceCount() < 100u);

    // Switch back to Scene 04 via Recent Files selectable, then reload Scene 01 for IGFD step 7
    driver.pressKey(GLFW_KEY_O, GLFW_MOD_CONTROL);
    REQUIRE(app.getUI()->isFileLoaderVisible());
    driver.clickSelectable(kLoaderWin, scene04, 0, /*allowRootWindowMatch=*/true);
    driver.clickWidget(kLoaderWin, "Load");
    driver.step(4);
    REQUIRE_FALSE(app.getUI()->isFileLoaderVisible());
    REQUIRE(app.getUI()->getCurrentFile() == scene04);
    REQUIRE(app.getScene()->getInstanceCount() >= 110u);

    driver.pressKey(GLFW_KEY_O, GLFW_MOD_CONTROL);
    REQUIRE(app.getUI()->isFileLoaderVisible());
    driver.clickSelectable(kLoaderWin, scene01, 0, /*allowRootWindowMatch=*/true);
    driver.clickWidget(kLoaderWin, "Load");
    driver.step(4);
    REQUIRE_FALSE(app.getUI()->isFileLoaderVisible());
    REQUIRE(app.getUI()->getCurrentFile() == scene01);
    REQUIRE(app.getScene()->getInstanceCount() < 100u);

    // Verify live GuiCoverageLedger JSON emission into a self-cleaning ScopedTempDir
    {
        const ScopedTempDir ledgerDir(std::filesystem::temp_directory_path() / "usd_vk_gui_ledger_live_verify");
        const auto ledgerPath = ledgerDir.path / "gui_ledger.json";
        const auto counts = GuiCoverageLedger::instance().counts();
        REQUIRE(counts.menus >= 1u);
        REQUIRE(counts.menuItems >= 1u);
        REQUIRE(counts.windows >= 1u);
        REQUIRE(counts.buttons >= 1u);
        REQUIRE(counts.selectables >= 1u);
        REQUIRE(counts.textInputs >= 1u);
        REQUIRE(GuiCoverageLedger::instance().writeJsonToPath(ledgerPath));
        REQUIRE(std::filesystem::exists(ledgerPath));
        std::ifstream ifs(ledgerPath);
        std::ostringstream ss;
        ss << ifs.rdbuf();
        const std::string jsonText = ss.str();
        REQUIRE(jsonText.find("\"schema_version\": 1") != std::string::npos);
        REQUIRE(jsonText.find("File > Open USD / MaterialX...") != std::string::npos);
        REQUIRE(jsonText.find("RecentFiles::") != std::string::npos);
    }

    // 7. Real ImGuiFileDialog: Browse... -> Cancel -> Browse... -> Search/Select/OK -> Parent Close Cleanup
    driver.pressKey(GLFW_KEY_O, GLFW_MOD_CONTROL);
    REQUIRE(app.getUI()->isFileLoaderVisible());

    // 7a. Open IGFD via Browse... and dismiss via real IGFD Cancel button
    driver.clickWidget(kLoaderWin, "Browse...");
    driver.step(2);
    REQUIRE(IGFD::FileDialog::Instance()->IsOpened("ChooseUSDFile"));
    const std::string kIgfdWin = "Choose USD / MaterialX File##ChooseUSDFile";
    REQUIRE(ImGui::FindWindowByName(kIgfdWin.c_str()) != nullptr);

    driver.clickWidget(kIgfdWin, "Cancel", 0, /*allowRootWindowMatch=*/true);
    driver.step(2);
    REQUIRE_FALSE(IGFD::FileDialog::Instance()->IsOpened("ChooseUSDFile"));
    REQUIRE(app.getUI()->isFileLoaderVisible());

    // 7b. Switch to Scene 04, clear ##FilePath, open IGFD, navigate/search/select 01_cornell_box_gi.usda,
    //     confirm OK, verify IGFD populated ##FilePath, and Load back into Scene 01!
    driver.clickSelectable(kLoaderWin, scene04, 0, /*allowRootWindowMatch=*/true);
    driver.clickWidget(kLoaderWin, "Load");
    driver.step(4);
    REQUIRE_FALSE(app.getUI()->isFileLoaderVisible());
    REQUIRE(app.getUI()->getCurrentFile() == scene04);
    REQUIRE(app.getScene()->getInstanceCount() >= 110u);

    driver.pressKey(GLFW_KEY_O, GLFW_MOD_CONTROL);
    REQUIRE(app.getUI()->isFileLoaderVisible());
    driver.typeIntoInputText(kLoaderWin, "##FilePath", "", /*pressEnter=*/false);
    // Confirm ##FilePath is genuinely empty before opening IGFD (Load must refuse and keep dialog open).
    driver.clickWidget(kLoaderWin, "Load");
    driver.step(1);
    REQUIRE(app.getUI()->isFileLoaderVisible());

    driver.clickWidget(kLoaderWin, "Browse...");
    driver.step(2);
    REQUIRE(IGFD::FileDialog::Instance()->IsOpened("ChooseUSDFile"));

    // Navigate IGFD to data/scenes via path edit "E" button, search, and select 01_cornell_box_gi.usda.
    const auto scenesDir = std::filesystem::path(TEST_DATA_DIR) / "scenes";
    REQUIRE(driver.findWidget(kIgfdWin, "E", 0, true).has_value());
    driver.clickWidget(kIgfdWin, "E", 0, true);
    driver.step(1);
    REQUIRE(driver.findWidget(kIgfdWin, "##pathedition", 0, true).has_value());
    driver.typeIntoInputText(kIgfdWin, "##pathedition", scenesDir.string(), /*pressEnter=*/true, true);
    driver.step(2);

    REQUIRE(driver.findWidget(kIgfdWin, "##InputImGuiFileDialogSearchField", 0, true).has_value());
    driver.typeIntoInputText(kIgfdWin, "##InputImGuiFileDialogSearchField", "01_cornell", false, true);
    driver.step(2);

    const bool hasFileRow = driver.findWidget(kIgfdWin, "01_cornell_box_gi.usda", 0, true).has_value();
    const bool hasFileNameInput = driver.findWidget(kIgfdWin, "##FileName", 0, true).has_value();
    REQUIRE((hasFileRow || hasFileNameInput));
    if (hasFileRow) {
        driver.clickWidget(kIgfdWin, "01_cornell_box_gi.usda", 0, true);
        driver.step(1);
    } else {
        driver.typeIntoInputText(kIgfdWin, "##FileName", "01_cornell_box_gi.usda", false, true);
        driver.step(1);
    }
    driver.clickWidget(kIgfdWin, "OK", 0, true);
    driver.step(2);
    REQUIRE_FALSE(IGFD::FileDialog::Instance()->IsOpened("ChooseUSDFile"));
    REQUIRE(IGFD::FileDialog::Instance()->IsOk());

    const std::filesystem::path igfdSelectedPath = IGFD::FileDialog::Instance()->GetFilePathName();
    REQUIRE(igfdSelectedPath.filename() == "01_cornell_box_gi.usda");
    REQUIRE(std::filesystem::exists(igfdSelectedPath));
    REQUIRE(std::filesystem::equivalent(igfdSelectedPath, scene01));

    // Confirm IGFD populated Open USD / MaterialX File's ##FilePath without auto-closing,
    // and that clicking Load now resolves and loads 01_cornell_box_gi.usda cleanly.
    REQUIRE(app.getUI()->isFileLoaderVisible());
    driver.clickWidget(kLoaderWin, "Load");
    driver.step(4);
    REQUIRE_FALSE(app.getUI()->isFileLoaderVisible());
    const std::filesystem::path loadedViaIgfd = app.getUI()->getCurrentFile();
    REQUIRE(loadedViaIgfd.filename() == "01_cornell_box_gi.usda");
    REQUIRE(std::filesystem::equivalent(loadedViaIgfd, scene01));
    REQUIRE(app.getScene()->getInstanceCount() < 100u);

    // 7c. Open IGFD a third time, then close the PARENT File Loader window -> MUST also close IGFD!
    driver.pressKey(GLFW_KEY_O, GLFW_MOD_CONTROL);
    REQUIRE(app.getUI()->isFileLoaderVisible());
    driver.clickWidget(kLoaderWin, "Browse...");
    driver.step(2);
    REQUIRE(IGFD::FileDialog::Instance()->IsOpened("ChooseUSDFile"));

    // Bring parent loader window to front via title bar or close button & click Cancel
    driver.closeWindowViaTitleBarX(kLoaderWin);
    driver.step(2);
    REQUIRE_FALSE(app.getUI()->isFileLoaderVisible());
    REQUIRE_FALSE(IGFD::FileDialog::Instance()->IsOpened("ChooseUSDFile"));

    REQUIRE(ctx->getValidationErrorCount() == 0u);
    driver.detachTracker();
    app.shutdown();
}

// ============================================================================
// Menus (Show Stats, Help -> About, Reset Camera), Window Dragging, Title-Bar X Close,
// GPU Profiler Telemetry, Mouse/Text/Active Isolation & Esc / Alt+F4 / File -> Exit
// ============================================================================

TEST_CASE("GUI Dialogs 2: View/Help Menus, Window Drag & Close X, Profiler Telemetry, Isolation & Esc/Exit",
          "[gui][menus][isolation][escape]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_MenusIsolation", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));

    GuiHumanDriver driver(app);
    driver.step(6);

    VulkanContext* ctx = app.getVulkanContext();
    Renderer* ren = app.getRenderer();
    Camera* cam = app.getCamera();
    ImGuiUI* ui = app.getUI();

    const glm::vec3 authoredPos = cam->getPosition();

    // 1. View -> Show Stats toggle OFF, then Help -> About re-shows Stats!
    REQUIRE(ui->isStatsVisible());
    driver.clickViewCheckbox("Show Stats");
    REQUIRE_FALSE(ui->isStatsVisible());

    driver.openMenuPath({"Help", "About"});
    driver.step(1);
    REQUIRE(ui->isStatsVisible());

    // 2. View -> Reset / Frame Camera resets moved camera back to authored USD pose
    driver.performViewportDrag(GLFW_MOUSE_BUTTON_LEFT, GLFW_MOD_ALT, 760.0, 360.0, +160.0, +60.0, 4,
                               ViewportDragMode::Tumble);
    REQUIRE(glm::length(cam->getPosition() - authoredPos) > 0.2f);
    driver.openMenuPath({"View", "Reset / Frame Camera"});
    driver.step(1);
    REQUIRE(cam->getPosition().x == Approx(authoredPos.x).margin(5e-3f));
    REQUIRE(cam->getPosition().y == Approx(authoredPos.y).margin(5e-3f));
    REQUIRE(cam->getPosition().z == Approx(authoredPos.z).margin(5e-3f));

    // 3. Open GPU Profiler & Telemetry + Lumen GI Controls + Scene Outliner -> 0 overlaps + live telemetry!
    driver.clickViewCheckbox("GPU Profiler & Telemetry");
    driver.clickViewCheckbox("Lumen GI & Render Controls");
    driver.clickViewCheckbox("Scene Outliner");
    driver.step(6);
    GuiHumanDriver::requireNoWindowOverlap(
        {"Stats", "Scene Outliner", "Lumen GI Controls", "GPU Profiler & Telemetry"});

    REQUIRE(ren->isGpuProfilerSupported());
    REQUIRE(ren->getTotalGpuMs() > 0.0);
    REQUIRE_FALSE(ren->getGpuPassTimings().empty());
    bool hasPositivePass = false;
    for (const auto& t : ren->getGpuPassTimings()) {
        REQUIRE(std::isfinite(t.durationMs));
        REQUIRE(t.durationMs >= 0.0);
        if (t.durationMs > 0.0) {
            hasPositivePass = true;
        }
    }
    REQUIRE(hasPositivePass);

    // 4. Drag Lumen GI Controls title bar & verify position changes accurately
    ImGuiWindow* giWin = ImGui::FindWindowByName("Lumen GI Controls");
    REQUIRE(giWin != nullptr);
    const ImVec2 posBeforeDrag = giWin->Pos;
    driver.dragWindowTitleBar("Lumen GI Controls", -140.0f, +50.0f, 6);
    REQUIRE(giWin->Pos.x == Approx(posBeforeDrag.x - 140.0f).margin(8.0f));
    REQUIRE(giWin->Pos.y == Approx(posBeforeDrag.y + 50.0f).margin(8.0f));

    // 5. Close floating panels via REAL title-bar 'X' button ("#CLOSE")
    driver.closeWindowViaTitleBarX("Lumen GI Controls");
    REQUIRE_FALSE(ui->isGIControlsVisible());
    driver.closeWindowViaTitleBarX("GPU Profiler & Telemetry");
    REQUIRE_FALSE(ui->isGpuProfilerVisible());
    driver.closeWindowViaTitleBarX("Scene Outliner");
    REQUIRE_FALSE(ui->isSceneOutlinerVisible());
    driver.closeWindowViaTitleBarX("Stats");
    REQUIRE_FALSE(ui->isStatsVisible());

    // Re-show Stats for mouse-capture isolation tests
    driver.clickViewCheckbox("Show Stats");
    driver.step(2);
    REQUIRE(ui->isStatsVisible());

    // 6. Mouse capture isolation over Stats + drag continuity across Stats
    {
        ImGuiWindow* statsWin = ImGui::FindWindowByName("Stats");
        REQUIRE(statsWin != nullptr);
        const float sx = statsWin->Pos.x + statsWin->Size.x * 0.5f;
        const float sy = statsWin->Pos.y + statsWin->Size.y * 0.5f;

        driver.moveCursor(sx, sy, 2);
        REQUIRE(ImGui::GetIO().WantCaptureMouse);

        const glm::vec3 posLocked = cam->getPosition();
        const float radLocked = cam->getRadius();

        app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, GLFW_MOD_ALT);
        REQUIRE(app.getActiveDragMode() == ViewportDragMode::None);
        for (int i = 1; i <= 4; ++i) {
            driver.moveCursor(sx + i * 10.0f, sy + i * 8.0f, 1);
        }
        app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
        app.simulateScroll(+3.0);
        driver.step(1);
        REQUIRE(cam->getPosition() == posLocked);
        REQUIRE(cam->getRadius() == radLocked);

        // Start drag in open viewport, sweep directly across Stats, release while over Stats
        const double ox = 820.0;
        const double oy = 380.0;
        driver.moveCursor(static_cast<float>(ox), static_cast<float>(oy), 2);
        REQUIRE_FALSE(ImGui::GetIO().WantCaptureMouse);

        app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, GLFW_MOD_ALT);
        REQUIRE(app.getActiveDragMode() == ViewportDragMode::Tumble);
        float prevAz = cam->getAzimuth();
        for (int i = 1; i <= 5; ++i) {
            const float t = static_cast<float>(i) / 5.0f;
            driver.moveCursor(static_cast<float>(ox) + (sx - static_cast<float>(ox)) * t,
                              static_cast<float>(oy) + (sy - static_cast<float>(oy)) * t, 1);
            REQUIRE(cam->getAzimuth() > prevAz);
            prevAz = cam->getAzimuth();
        }
        app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
        REQUIRE(app.getActiveDragMode() == ViewportDragMode::None);
        REQUIRE_FALSE(app.isMouseDragging());
        const float azFinal = cam->getAzimuth();
        driver.moveCursor(static_cast<float>(ox), static_cast<float>(oy), 2);
        REQUIRE(cam->getAzimuth() == azFinal);
    }

    // 7. WantTextInput & IsAnyItemActive hotkey isolation
    {
        // 7a. WantTextInput inside File Loader InputText("##FilePath") blocks Space, F, A, Home, Esc!
        driver.pressKey(GLFW_KEY_O, GLFW_MOD_CONTROL);
        REQUIRE(ui->isFileLoaderVisible());
        driver.clickWidget("Open USD / MaterialX File", "##FilePath");
        REQUIRE(ImGui::GetIO().WantTextInput);

        const bool playBefore = app.isPlaying();
        const glm::vec3 camPosBefore = cam->getPosition();

        driver.pressKey(GLFW_KEY_SPACE);
        driver.pressKey(GLFW_KEY_F);
        driver.pressKey(GLFW_KEY_A);
        driver.pressKey(GLFW_KEY_HOME);
        REQUIRE(app.isPlaying() == playBefore);
        REQUIRE(cam->getPosition() == camPosBefore);

        // Esc while InputText is focused MUST NOT quit app (cancels text input only, leaving File Loader open)!
        driver.pressKey(GLFW_KEY_ESCAPE);
        REQUIRE(app.isRunning());
        REQUIRE(glfwWindowShouldClose(app.getWindow()) == GLFW_FALSE);
        REQUIRE(ui->isFileLoaderVisible());
        REQUIRE_FALSE(ImGui::GetIO().WantTextInput);

        // Second Esc while File Loader is open dismisses File Loader without quitting app!
        driver.pressKey(GLFW_KEY_ESCAPE);
        REQUIRE(app.isRunning());
        REQUIRE(glfwWindowShouldClose(app.getWindow()) == GLFW_FALSE);
        REQUIRE_FALSE(ui->isFileLoaderVisible());

        // 7b. IsAnyItemActive() while dragging ##FrameSlider blocks Space / F / Esc!
        const auto slider = driver.findWidget("PlaybackControls", "##FrameSlider");
        REQUIRE(slider.has_value());
        const ImVec2 sp = slider->safeClickCenter();
        driver.moveCursor(sp.x, sp.y, 1);
        app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
        driver.step(1);
        REQUIRE(ImGui::IsAnyItemActive());

        const bool playLocked = app.isPlaying();
        driver.pressKey(GLFW_KEY_SPACE);
        driver.pressKey(GLFW_KEY_ESCAPE);
        REQUIRE(app.isPlaying() == playLocked);
        REQUIRE(app.isRunning());

        app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
        driver.step(2);
        REQUIRE_FALSE(ImGui::IsAnyItemActive());
    }

    // 8. Esc dismisses open dropdown menu popup WITHOUT quitting app!
    {
        const auto viewMenu = driver.findWidget("##MainMenuBar", "View");
        REQUIRE(viewMenu.has_value());
        driver.clickAt(viewMenu->safeClickCenter().x, viewMenu->safeClickCenter().y);
        REQUIRE(ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId));

        // Pressing Esc MUST close the popup and keep the engine running!
        driver.pressKey(GLFW_KEY_ESCAPE);
        REQUIRE(app.isRunning());
        REQUIRE(glfwWindowShouldClose(app.getWindow()) == GLFW_FALSE);
        REQUIRE_FALSE(ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId));
    }

    // 9. Non-quitting layered Esc: clears selection first, then empty Esc NEVER quits!
    driver.moveCursorToOpenViewport();
    app.setSelectedPrimPath("/World/Geometry/TallBox");
    driver.step(1);
    REQUIRE_FALSE(app.getSelection().empty());

    // Esc with non-empty selection clears selection without quitting!
    driver.pressKey(GLFW_KEY_ESCAPE);
    REQUIRE(app.getSelection().empty());
    REQUIRE(app.isRunning());
    REQUIRE(glfwWindowShouldClose(app.getWindow()) == GLFW_FALSE);

    // Esc with empty selection and no open popups/dialogs/marquee MUST NOT quit!
    driver.pressKey(GLFW_KEY_ESCAPE);
    REQUIRE(app.isRunning());
    REQUIRE(glfwWindowShouldClose(app.getWindow()) == GLFW_FALSE);
    REQUIRE(app.stepSingleFrame(1.0f / 60.0f));

    // Ctrl+Q cleanly requests shutdown!
    app.simulateKey(GLFW_KEY_Q, GLFW_PRESS, GLFW_MOD_CONTROL);
    app.simulateKey(GLFW_KEY_Q, GLFW_RELEASE, 0);
    REQUIRE_FALSE(app.isRunning());
    REQUIRE(glfwWindowShouldClose(app.getWindow()) == GLFW_TRUE);
    REQUIRE_FALSE(app.stepSingleFrame(1.0f / 60.0f));
    REQUIRE(ctx->getValidationErrorCount() == 0u);

    driver.detachTracker();
    app.shutdown();
}

// ============================================================================
// File -> Exit, Ctrl+Q & Alt+F4 Shutdown Verification
// ============================================================================

TEST_CASE("GUI Dialogs 3: File -> Exit Menu, Ctrl+Q & Alt+F4 Clean Shutdown", "[gui][menus][exit]") {
    // 1. File -> Exit via Main Menu Bar
    {
        Application app;
        INIT_APP_OR_SKIP(app, "GUI_Test_FileExit", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
        REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));
        GuiHumanDriver driver(app);
        driver.step(3);

        REQUIRE(app.isRunning());
        driver.openMenuPath({"File", "Exit"}, /*closeMenuAfter=*/false);
        REQUIRE_FALSE(app.isRunning());
        REQUIRE(glfwWindowShouldClose(app.getWindow()) == GLFW_TRUE);
        REQUIRE(app.getVulkanContext()->getValidationErrorCount() == 0u);
        driver.detachTracker();
        app.shutdown();
    }

    // 2. Ctrl+Q shortcut cleanly shuts down engine (while Esc never quits)
    {
        Application app;
        INIT_APP_OR_SKIP(app, "GUI_Test_CtrlQ", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
        GuiHumanDriver driver(app);
        driver.step(2);

        driver.pressKey(GLFW_KEY_ESCAPE);
        REQUIRE(app.isRunning());
        REQUIRE(glfwWindowShouldClose(app.getWindow()) == GLFW_FALSE);

        app.simulateKey(GLFW_KEY_Q, GLFW_PRESS, GLFW_MOD_CONTROL);
        app.simulateKey(GLFW_KEY_Q, GLFW_RELEASE, 0);
        REQUIRE_FALSE(app.isRunning());
        REQUIRE(glfwWindowShouldClose(app.getWindow()) == GLFW_TRUE);
        REQUIRE(app.getVulkanContext()->getValidationErrorCount() == 0u);
        driver.detachTracker();
        app.shutdown();
    }

    // 3. Alt+F4 shortcut cleanly shuts down engine
    {
        Application app;
        INIT_APP_OR_SKIP(app, "GUI_Test_AltF4", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
        GuiHumanDriver driver(app);
        driver.step(2);

        app.simulateKey(GLFW_KEY_F4, GLFW_PRESS, GLFW_MOD_ALT);
        app.simulateKey(GLFW_KEY_F4, GLFW_RELEASE, 0);
        REQUIRE_FALSE(app.isRunning());
        REQUIRE(glfwWindowShouldClose(app.getWindow()) == GLFW_TRUE);
        REQUIRE(app.getVulkanContext()->getValidationErrorCount() == 0u);
        driver.detachTracker();
        app.shutdown();
    }
}

// ============================================================================
// Exhaustive CLI Flag Parser Coverage (incl. ALab, --screenshot-ui, --ui-panels,
// --select-prim), Composite CLI End-to-End Run & Zero Root ./imgui.ini Verification
// ============================================================================

TEST_CASE("GUI CLI: Exhaustive CLI Flag Parser, Composite --screenshot-ui & Zero Stray ./imgui.ini",
          "[gui][cli][teardown]") {
    namespace fs = std::filesystem;

    SECTION("All supported flags including ALab and UI capture flags parse cleanly") {
        const char* argv[] = {
            "usd_vulkan_engine",
            "--scene",
            "data/scenes/01_cornell_box_gi.usda",
            "--render-mode",
            "openpbr",
            "--debug-view",
            "normals",
            "--tonemap",
            "agx",
            "--upscaler",
            "taau",
            "--upscale-scale",
            "0.67",
            "--gpu-skinning",
            "--no-gpu-culling",
            "--mtlx-live-shaders",
            "--async-compute",
            "--mt-recording",
            "--shader-hot-reload",
            "--no-rt",
            "--camera",
            "/root/cameras/renderCam",
            "--exposure",
            "1.75",
            "--frame",
            "1004",
            "--purpose",
            "both",
            "--mat-purpose",
            "all",
            "--curves",
            "tube",
            "--max-curve-verts",
            "4500000",
            "--max-tex-dim",
            "2048",
            "--vram-budget-mb",
            "4096",
            "--acescg-exr",
            "--pause",
            "--headless",
            "--frames",
            "16",
            "--width",
            "1920",
            "--height",
            "1080",
            "--no-validation",
            "--screenshot",
            "out.png",
            "--screenshot-ui",
            "out_ui.png",
            "--ui-panels",
            "stats,gi,outliner,profiler",
            "--select-prim",
            "/root/sets/alab",
            "--exr-out",
            "out.exr",
        };
        CliOptions opts;
        std::string err;
        REQUIRE(usd_vk::parseCommandLineArgs(static_cast<int>(std::size(argv)), argv, opts, &err));
        REQUIRE(err.empty());
        REQUIRE_FALSE(opts.showHelp);
        REQUIRE(opts.assetPath == "data/scenes/01_cornell_box_gi.usda");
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
        REQUIRE(opts.cameraName == "/root/cameras/renderCam");
        REQUIRE(opts.exposure == Approx(1.75f));
        REQUIRE(opts.hasStartFrame);
        REQUIRE(opts.startFrame == Approx(1004.0));
        REQUIRE(opts.sceneLoadOptions.purposeMode == RenderPurposeMode::RenderAndProxy);
        REQUIRE(opts.sceneLoadOptions.materialPurposeMode == MaterialPurposeMode::AllPurpose);
        REQUIRE(opts.sceneLoadOptions.curveMode == CurveTessellationMode::Tubular);
        REQUIRE(opts.sceneLoadOptions.maxCurveVerticesBudget == 4500000ull);
        REQUIRE(opts.maxTextureDimension == 2048u);
        REQUIRE(opts.vramBudgetMB == 4096ull);
        REQUIRE(opts.convertExrAcesCgToLinearSrgb);
        REQUIRE(opts.pauseAnimation);
        REQUIRE(opts.headless);
        REQUIRE(opts.framesExplicitlySet);
        REQUIRE(opts.maxFrames == 16u);
        REQUIRE(opts.width == 1920);
        REQUIRE(opts.height == 1080);
        REQUIRE_FALSE(opts.enableValidation);
        REQUIRE(opts.screenshotPath == fs::path("out.png"));
        REQUIRE(opts.screenshotUiPath == fs::path("out_ui.png"));
        REQUIRE(opts.uiPanels.customized);
        REQUIRE(opts.uiPanels.stats);
        REQUIRE(opts.uiPanels.gi);
        REQUIRE(opts.uiPanels.outliner);
        REQUIRE_FALSE(opts.uiPanels.skeleton);
        REQUIRE(opts.uiPanels.profiler);
        REQUIRE(opts.selectPrimPath == "/root/sets/alab");
        REQUIRE(opts.exrOutPath == fs::path("out.exr"));
    }

    SECTION("Aliases, --ui-panels none/all, numeric --camera, --help & headless --screenshot-ui 24-frame default") {
        {
            const char* argv[] = {"usd_vulkan_engine", "--help"};
            CliOptions opts;
            std::string err;
            REQUIRE(usd_vk::parseCommandLineArgs(2, argv, opts, &err));
            REQUIRE(opts.showHelp);
        }
        {
            const char* argv[] = {"usd_vulkan_engine", "--headless",  "--screenshot-ui",
                                  "ui_cap.png",        "--ui-panels", "all"};
            CliOptions opts;
            std::string err;
            REQUIRE(usd_vk::parseCommandLineArgs(6, argv, opts, &err));
            REQUIRE(opts.screenshotUiPath == fs::path("ui_cap.png"));
            REQUIRE(opts.maxFrames == 24u);
            REQUIRE(opts.uiPanels.customized);
            REQUIRE(opts.uiPanels.stats);
            REQUIRE(opts.uiPanels.gi);
            REQUIRE(opts.uiPanels.outliner);
            REQUIRE(opts.uiPanels.skeleton);
            REQUIRE(opts.uiPanels.profiler);
        }
        {
            const char* argv[] = {
                "usd_vulkan_engine", "--camera", "2",        "--ui-panels", "none",        "--purpose",     "proxy",
                "--mat-purpose",     "preview",  "--curves", "ribbon",      "--wireframe", "--start-frame", "12.5"};
            CliOptions opts;
            std::string err;
            REQUIRE(usd_vk::parseCommandLineArgs(static_cast<int>(std::size(argv)), argv, opts, &err));
            REQUIRE(opts.cameraIndex == 2);
            REQUIRE(opts.cameraName.empty());
            REQUIRE(opts.renderMode == RenderMode::Wireframe);
            REQUIRE(opts.startFrame == Approx(12.5));
            REQUIRE(opts.sceneLoadOptions.purposeMode == RenderPurposeMode::Proxy);
            REQUIRE(opts.sceneLoadOptions.materialPurposeMode == MaterialPurposeMode::Preview);
            REQUIRE(opts.sceneLoadOptions.curveMode == CurveTessellationMode::Ribbon);
            REQUIRE(opts.uiPanels.customized);
            REQUIRE_FALSE(opts.uiPanels.stats);
            REQUIRE_FALSE(opts.uiPanels.gi);
            REQUIRE_FALSE(opts.uiPanels.outliner);
            REQUIRE_FALSE(opts.uiPanels.skeleton);
            REQUIRE_FALSE(opts.uiPanels.profiler);
        }
        for (const auto& [name, expected] :
             std::vector<std::pair<const char*, UpscalerBackend>>{{"none", UpscalerBackend::None},
                                                                  {"taau", UpscalerBackend::BuiltinTAAU},
                                                                  {"dlss", UpscalerBackend::DLSS},
                                                                  {"fsr", UpscalerBackend::FSR},
                                                                  {"xess", UpscalerBackend::XeSS}}) {
            const char* argv[] = {"usd_vulkan_engine", "--upscaler", name};
            CliOptions opts;
            std::string err;
            REQUIRE(usd_vk::parseCommandLineArgs(3, argv, opts, &err));
            REQUIRE(opts.upscalerConfig.backend == expected);
        }

        // --present-mode fifo|mailbox (default Auto)
        {
            const char* argvDefault[] = {"usd_vulkan_engine"};
            CliOptions optsDefault;
            std::string err;
            REQUIRE(usd_vk::parseCommandLineArgs(1, argvDefault, optsDefault, &err));
            REQUIRE(optsDefault.presentMode == usd_vk::PresentModePreference::Auto);

            const char* argvFifo[] = {"usd_vulkan_engine", "--present-mode", "fifo"};
            CliOptions optsFifo;
            REQUIRE(usd_vk::parseCommandLineArgs(3, argvFifo, optsFifo, &err));
            REQUIRE(optsFifo.presentMode == usd_vk::PresentModePreference::Fifo);

            const char* argvMailbox[] = {"usd_vulkan_engine", "--present-mode", "mailbox"};
            CliOptions optsMailbox;
            REQUIRE(usd_vk::parseCommandLineArgs(3, argvMailbox, optsMailbox, &err));
            REQUIRE(optsMailbox.presentMode == usd_vk::PresentModePreference::Mailbox);
        }

        // Issue #36: RayTracer / PathTracer CLI flags & automatic headless thermal-cap lift
        {
            const char* argvRt[] = {
                "usd_vulkan_engine", "--render-mode", "raytracer", "--rt-bounces", "6", "--rt-ao-samples", "4"};
            CliOptions optsRt;
            std::string err;
            REQUIRE(usd_vk::parseCommandLineArgs(static_cast<int>(std::size(argvRt)), argvRt, optsRt, &err));
            REQUIRE(optsRt.renderMode == RenderMode::RayTracer);
            REQUIRE(optsRt.rtMaxBounces == 6u);
            REQUIRE(optsRt.rtAoSamples == 4u);

            const char* argvPtAuto[] = {"usd_vulkan_engine", "--headless", "--render-mode", "pathtracer",
                                        "--frames",          "64",         "--spp",         "8",
                                        "--pt-bounces",      "12",         "--pt-denoiser", "off"};
            CliOptions optsPtAuto;
            REQUIRE(
                usd_vk::parseCommandLineArgs(static_cast<int>(std::size(argvPtAuto)), argvPtAuto, optsPtAuto, &err));
            REQUIRE(optsPtAuto.renderMode == RenderMode::PathTracer);
            REQUIRE(optsPtAuto.ptSamplesPerFrame == 8u);
            REQUIRE(optsPtAuto.ptMaxBounces == 12u);
            REQUIRE(optsPtAuto.ptDenoiserMode == usd_vk::PathDenoiserMode::Off);
            // Headless PT without explicit --max-samples auto-lifts thermal cap to frames * spp = 512
            REQUIRE_FALSE(optsPtAuto.maxAccumulatedSamplesExplicitlySet);
            REQUIRE(optsPtAuto.maxAccumulatedSamples == 512u);

            const char* argvPtCap[] = {"usd_vulkan_engine", "--headless", "--render-mode", "pt",
                                       "--frames",          "64",         "--spp",         "8",
                                       "--max-samples",     "64",         "--pt-denoiser", "svgf"};
            CliOptions optsPtCap;
            REQUIRE(usd_vk::parseCommandLineArgs(static_cast<int>(std::size(argvPtCap)), argvPtCap, optsPtCap, &err));
            REQUIRE(optsPtCap.renderMode == RenderMode::PathTracer);
            REQUIRE(optsPtCap.maxAccumulatedSamplesExplicitlySet);
            REQUIRE(optsPtCap.maxAccumulatedSamples == 64u);
            REQUIRE(optsPtCap.ptDenoiserMode == usd_vk::PathDenoiserMode::SvgfAtrous);

            const char* argvPtUncapped[] = {"usd_vulkan_engine", "--render-mode", "pt", "--max-samples", "0"};
            CliOptions optsPtUncapped;
            REQUIRE(usd_vk::parseCommandLineArgs(static_cast<int>(std::size(argvPtUncapped)), argvPtUncapped,
                                                 optsPtUncapped, &err));
            REQUIRE(optsPtUncapped.maxAccumulatedSamples == 0u);
        }
    }

    SECTION("Invalid CLI flags & values are rejected cleanly") {
        const std::vector<std::vector<const char*>> badInvocations = {
            {"usd_vulkan_engine", "--unknown-flag"},
            {"usd_vulkan_engine", "--spp", "0"},
            {"usd_vulkan_engine", "--spp", "65"},
            {"usd_vulkan_engine", "--max-samples", "-1"},
            {"usd_vulkan_engine", "--pt-bounces", "0"},
            {"usd_vulkan_engine", "--pt-bounces", "33"},
            {"usd_vulkan_engine", "--rt-bounces", "0"},
            {"usd_vulkan_engine", "--rt-bounces", "17"},
            {"usd_vulkan_engine", "--rt-ao-samples", "0"},
            {"usd_vulkan_engine", "--rt-ao-samples", "17"},
            {"usd_vulkan_engine", "--pt-denoiser", "bogus"},
            {"usd_vulkan_engine", "--scene", ""},
            {"usd_vulkan_engine", "--scene", "--headless"},
            {"usd_vulkan_engine", "--width"},
            {"usd_vulkan_engine", "--width", "0"},
            {"usd_vulkan_engine", "--width", "999999999999999999999"},
            {"usd_vulkan_engine", "--width", " 800"},
            {"usd_vulkan_engine", "--height", "-10"},
            {"usd_vulkan_engine", "--frames", "-1"},
            {"usd_vulkan_engine", "--render-mode", "bogus"},
            {"usd_vulkan_engine", "--debug-view", "bogus"},
            {"usd_vulkan_engine", "--tonemap", "bogus"},
            {"usd_vulkan_engine", "--present-mode"},
            {"usd_vulkan_engine", "--present-mode", "immediate"},
            {"usd_vulkan_engine", "--upscaler", "bogus"},
            {"usd_vulkan_engine", "--upscale-scale", "0.2"},
            {"usd_vulkan_engine", "--upscale-scale", "1.5"},
            {"usd_vulkan_engine", "--upscale-scale", "nan"},
            {"usd_vulkan_engine", "--camera", "-1"},
            {"usd_vulkan_engine", "--camera", ""},
            {"usd_vulkan_engine", "--exposure", "0"},
            {"usd_vulkan_engine", "--exposure", "inf"},
            {"usd_vulkan_engine", "--exposure", "nan"},
            {"usd_vulkan_engine", "--frame", "nan"},
            {"usd_vulkan_engine", "--start-frame", "inf"},
            {"usd_vulkan_engine", "--purpose", "bogus"},
            {"usd_vulkan_engine", "--mat-purpose", "bogus"},
            {"usd_vulkan_engine", "--curves", "bogus"},
            {"usd_vulkan_engine", "--max-curve-verts", "-5"},
            {"usd_vulkan_engine", "--max-tex-dim", "0"},
            {"usd_vulkan_engine", "--vram-budget-mb", "0"},
            {"usd_vulkan_engine", "--screenshot", ""},
            {"usd_vulkan_engine", "--screenshot", "--pause"},
            {"usd_vulkan_engine", "--screenshot-ui", ""},
            {"usd_vulkan_engine", "--screenshot-ui", "--pause"},
            {"usd_vulkan_engine", "--ui-panels", ""},
            {"usd_vulkan_engine", "--ui-panels", "stats,,gi"},
            {"usd_vulkan_engine", "--ui-panels", "stats,"},
            {"usd_vulkan_engine", "--ui-panels", "bogus_panel"},
            {"usd_vulkan_engine", "--select-prim", ""},
            {"usd_vulkan_engine", "--select-prim", "--headless"},
            {"usd_vulkan_engine", "--exr-out", ""},
            {"usd_vulkan_engine", "scene_a.usda", "scene_b.usda"},
        };
        for (const auto& args : badInvocations) {
            CliOptions opts;
            std::string err;
            REQUIRE_FALSE(usd_vk::parseCommandLineArgs(static_cast<int>(args.size()), args.data(), opts, &err));
            REQUIRE_FALSE(err.empty());
        }
    }

    SECTION("Headless CLI run with --screenshot-ui + --ui-panels + --select-prim produces composite PNG & zero "
            "./imgui.ini") {
        const fs::path cwdIni = fs::current_path() / "imgui.ini";
        const fs::path rootIni = fs::path(TEST_REPO_ROOT) / "imgui.ini";
        const bool hadCwdIni = fs::exists(cwdIni);
        const bool hadRootIni = fs::exists(rootIni);

        static std::atomic<uint64_t> cliTmpCnt{0};
        const fs::path outDir = fs::temp_directory_path() / ("usd_vk_gui_cli_out_" + std::to_string(++cliTmpCnt));
        ScopedTempDir outGuard(outDir);
        const fs::path outUiPng = outDir / "cli_composite_ui.png";

        const std::string cornell = scenePath("01_cornell_box_gi.usda").string();
        const std::string uiPngStr = outUiPng.string();
        const char* argv[] = {
            "usd_vulkan_engine", "--headless",
            "--width",           "960",
            "--height",          "540",
            "--frames",          "4",
            "--render-mode",     "lumen",
            "--tonemap",         "agx",
            "--ui-panels",       "stats,outliner,gi,profiler",
            "--select-prim",     "/World/Geometry/TallBox",
            "--screenshot-ui",   uiPngStr.c_str(),
            cornell.c_str(),
        };
        CliOptions opts;
        std::string err;
        REQUIRE(usd_vk::parseCommandLineArgs(static_cast<int>(std::size(argv)), argv, opts, &err));

        Application app;
        app.setMaxFrames(opts.maxFrames);
        app.setRenderMode(opts.renderMode);
        app.setTonemapMode(opts.tonemapMode);
        app.setScreenshotUiPath(opts.screenshotUiPath);
        app.setInitialUiPanels(opts.uiPanels.stats, opts.uiPanels.gi, opts.uiPanels.outliner, opts.uiPanels.skeleton,
                               opts.uiPanels.profiler);
        app.setSelectedPrimPath(opts.selectPrimPath);

        INIT_APP_OR_SKIP(app, "GUI_Test_CLI_Composite", opts.width, opts.height,
                         /*enableValidationLayers=*/true, opts.headless);
        REQUIRE(app.loadScene(opts.assetPath));
        REQUIRE(app.getUI()->isStatsVisible());
        REQUIRE(app.getUI()->isGIControlsVisible());
        REQUIRE(app.getUI()->isSceneOutlinerVisible());
        REQUIRE(app.getUI()->isGpuProfilerVisible());
        REQUIRE_FALSE(app.getUI()->isSkeletonInspectorVisible());
        REQUIRE(app.getSelectedPrimPath() == "/World/Geometry/TallBox");

        app.run();

        REQUIRE(app.getRenderedFrameCount() == 4u);
        REQUIRE(app.getVulkanContext()->getValidationErrorCount() == 0u);
        REQUIRE(fs::exists(outUiPng));
        REQUIRE(fs::file_size(outUiPng) > 1024u);

        int w = 0, h = 0, ch = 0;
        unsigned char* img = stbi_load(outUiPng.string().c_str(), &w, &h, &ch, 4);
        REQUIRE(img != nullptr);
        REQUIRE(w == 960);
        REQUIRE(h == 540);
        stbi_image_free(img);

        app.shutdown();

        REQUIRE(fs::exists(cwdIni) == hadCwdIni);
        REQUIRE(fs::exists(rootIni) == hadRootIni);
    }

    SECTION("GuiCoverageLedger serializes all 10 categories with valid JSON escaping and rejects directories") {
        const ScopedTempDir tmp(fs::temp_directory_path() / "usd_vk_gui_ledger_unit_test");
        GuiCoverageLedger ledger(/*autoFlushOnExit=*/false);
        ledger.recordMenu("Edit");
        ledger.recordMenuItem("Edit > Clear Selection");
        ledger.recordWindow("Open USD / MaterialX File");
        ledger.recordWindow("##Popup_ignored");
        ledger.recordButton("Open USD / MaterialX File", "Load \"USD\"");
        ledger.recordCheckbox("View", "Show Stats");
        ledger.recordSlider("Lumen GI Controls", "Exposure");
        ledger.recordCombo("Lumen GI Controls", "Upscaler");
        ledger.recordSelectable("Open USD / MaterialX File", "RecentFiles::C:\\path\\scene\t1.usda");
        ledger.recordTreeNode("Scene Outliner", "TallBox");
        ledger.recordTextInput("Open USD / MaterialX File", "##FilePath");

        const auto c = ledger.counts();
        REQUIRE(c.menus == 1u);
        REQUIRE(c.menuItems == 1u);
        REQUIRE(c.windows == 1u);
        REQUIRE(c.buttons == 1u);
        REQUIRE(c.checkboxes == 1u);
        REQUIRE(c.sliders == 1u);
        REQUIRE(c.combos == 1u);
        REQUIRE(c.selectables == 1u);
        REQUIRE(c.treeNodes == 1u);
        REQUIRE(c.textInputs == 1u);
        REQUIRE(c.total() == 10u);

        REQUIRE_FALSE(ledger.writeJsonToPath(tmp.path)); // Rejects directory path
        const fs::path outJson = tmp.path / "nested" / "ledger.json";
        REQUIRE(ledger.writeJsonToPath(outJson));
        std::ifstream ifs(outJson);
        std::ostringstream ss;
        ss << ifs.rdbuf();
        const std::string text = ss.str();
        REQUIRE(text.find("\"total_unique_interactions\": 10") != std::string::npos);
        REQUIRE(text.find("Load \\\"USD\\\"") != std::string::npos);
        REQUIRE(text.find("C:\\\\path\\\\scene\\t1.usda") != std::string::npos);
        REQUIRE(text.find("##Popup_ignored") == std::string::npos);
    }

    SECTION("Interactive ImGuiContext INI persistence resolves inside OS user config dir, never CWD ./imgui.ini") {
        if (!hasDisplayEnvironment()) {
            SKIP("No X11/Wayland display available for ImGuiContext INI test");
        }
        const fs::path cwdIni = fs::current_path() / "imgui.ini";
        const bool hadCwdIni = fs::exists(cwdIni);

        Application app;
        app.setIniPersistenceEnabled(true);
        app.setInputLockedForTesting(true);
        // Non-headless triggers INI persistence inside OS user config directory
        REQUIRE(app.initialize("GUI_Test_IniPath", 640, 480, /*enableValidationLayers=*/true, /*headless=*/false));
        const std::string iniPath = app.getImGuiContext()->getIniFilename();
        REQUIRE_FALSE(iniPath.empty());
        REQUIRE(iniPath.find("usd_vulkan_engine") != std::string::npos);
        REQUIRE(fs::path(iniPath).filename() == "imgui.ini");
        REQUIRE(fs::path(iniPath).parent_path() != fs::current_path());
        REQUIRE(app.getVulkanContext()->getValidationErrorCount() == 0u);
        app.shutdown();

        REQUIRE(fs::exists(cwdIni) == hadCwdIni);
    }

    SECTION("Issue #2: Application clean shutdown on VK_ERROR_DEVICE_LOST and --present-mode fifo") {
        Application app;
        app.setIniPersistenceEnabled(false);
        app.setInputLockedForTesting(true);
        app.setPreferredPresentMode(usd_vk::PresentModePreference::Fifo);
        REQUIRE(app.initialize("GUI_Test_DeviceLost", 320, 240, /*enableValidationLayers=*/true, /*headless=*/true));
        REQUIRE(app.getVulkanContext()->getSwapchain().getActivePresentMode() == vk::PresentModeKHR::eFifo);
        REQUIRE_FALSE(app.wasDeviceLost());
        REQUIRE(app.stepSingleFrame(0.016f));

        app.getVulkanContext()->markDeviceLost("GUI unit test synthetic device lost");
        REQUIRE_FALSE(app.stepSingleFrame(0.016f));
        REQUIRE(app.wasDeviceLost());
        REQUIRE(app.getVulkanContext()->getValidationErrorCount() == 0u);
        app.shutdown();
    }
}
