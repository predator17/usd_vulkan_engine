#include "gui/gui_test_harness.hpp"

#include <stb_image.h>

#include <atomic>
#include <chrono>
#include <fstream>
#include <sstream>
#include <thread>

using Catch::Approx;
using namespace usd_vk;
using namespace usd_vk::gui_test;

// ============================================================================
// All 4 Render Modes, 9 Debug Views, 3 Tonemappers & View -> Wireframe Checkbox
// ============================================================================

TEST_CASE("GUI Render 1: All 4 Render Modes, Wireframe Toggle, 9 Debug Views & 3 Tonemappers via Menus",
          "[gui][render][menus][modes]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_RenderModes", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));

    GuiHumanDriver driver(app);
    driver.step(6);

    Renderer* ren      = app.getRenderer();
    VulkanContext* ctx = app.getVulkanContext();

    // 1. All 4 Render Modes via View -> Render Mode
    const std::pair<const char*, RenderMode> renderModes[] = {
        {"Lumen GI (Hybrid RT)",   RenderMode::LumenGI},
        {"OpenPBR (Direct + Env)", RenderMode::OpenPBR},
        {"Solid",                  RenderMode::Solid},
        {"Wireframe",              RenderMode::Wireframe},
    };
    for (const auto& [label, mode] : renderModes) {
        driver.openMenuPath({"View", "Render Mode", label});
        REQUIRE(ren->getRenderMode() == mode);
        driver.step(3);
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

    // 2. View -> Wireframe Mode checkbox OFF (restores Solid) AND back ON (Wireframe), then OFF again!
    REQUIRE(ren->isWireframeMode());
    driver.clickViewCheckbox("Wireframe Mode");
    REQUIRE_FALSE(ren->isWireframeMode());
    REQUIRE(ren->getRenderMode() == RenderMode::Solid);

    driver.clickViewCheckbox("Wireframe Mode");
    REQUIRE(ren->isWireframeMode());
    REQUIRE(ren->getRenderMode() == RenderMode::Wireframe);
    driver.step(2);

    driver.clickViewCheckbox("Wireframe Mode");
    REQUIRE_FALSE(ren->isWireframeMode());
    REQUIRE(ren->getRenderMode() == RenderMode::Solid);

    driver.openMenuPath({"View", "Render Mode", "Lumen GI (Hybrid RT)"});
    REQUIRE(ren->getRenderMode() == RenderMode::LumenGI);
    driver.step(4);

    // 3. All 9 GI / Material Debug views via View -> GI / Material Debug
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
        driver.openMenuPath({"View", "GI / Material Debug", label});
        REQUIRE(ren->getDebugView() == view);
        driver.step(2);
        uint32_t w = 0, h = 0;
        std::vector<float> hdr;
        REQUIRE(ren->captureLinearHDR(*ctx, w, h, hdr));
        REQUIRE(analyzeHDR(hdr).nonFinite == 0u);
        REQUIRE(ctx->getValidationErrorCount() == 0u);
    }
    driver.openMenuPath({"View", "GI / Material Debug", "Final"});
    driver.step(6);

    // 4. All 3 Tonemapper modes + visual pixel verification
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> imgACES, imgAgX, imgNone;

    driver.openMenuPath({"View", "Tonemapper", "ACES Filmic"});
    REQUIRE(ren->getTonemapMode() == TonemapMode::ACES);
    driver.step(2);
    REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgACES));

    driver.openMenuPath({"View", "Tonemapper", "AgX"});
    REQUIRE(ren->getTonemapMode() == TonemapMode::AgX);
    driver.step(2);
    REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgAgX));

    driver.openMenuPath({"View", "Tonemapper", "None (Linear)"});
    REQUIRE(ren->getTonemapMode() == TonemapMode::None);
    driver.step(2);
    REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgNone));

    REQUIRE(meanAbsDiffRGBA8(imgACES, imgAgX) > 0.005f);
    REQUIRE(meanAbsDiffRGBA8(imgACES, imgNone) > 0.01f);
    REQUIRE(meanAbsDiffRGBA8(imgAgX, imgNone) > 0.01f);

    driver.openMenuPath({"View", "Tonemapper", "ACES Filmic"});
    REQUIRE(ctx->getValidationErrorCount() == 0u);
    driver.detachTracker();
    app.shutdown();
}

// ============================================================================
// ALL 23+ Interactive Controls in Lumen GI Controls (Click, Drag, Ctrl+Click,
// Combo Popups, Real Mouse Wheel Scrolling) + Composite ImGui Pixel Verification
// ============================================================================

TEST_CASE("GUI Render 2: All 23 Controls in Lumen GI Controls (with Real Wheel Scroll) & Composite Screenshot Verification",
          "[gui][lumen][controls][composite][widgets]") {
    Application app;
    INIT_APP_OR_SKIP(app, "GUI_Test_AllGIControls", kGuiWidth, kGuiHeight, /*validation=*/true, /*headless=*/true);
    REQUIRE(app.loadScene(scenePath("01_cornell_box_gi.usda").string()));

    GuiHumanDriver driver(app);
    driver.step(6);

    Renderer* ren      = app.getRenderer();
    VulkanContext* ctx = app.getVulkanContext();
    const std::string kWin = "Lumen GI Controls";

    // Open Lumen GI Controls via View menu
    REQUIRE_FALSE(app.getUI()->isGIControlsVisible());
    driver.clickViewCheckbox("Lumen GI & Render Controls");
    driver.step(2);
    REQUIRE(app.getUI()->isGIControlsVisible());

    // ------------------------------------------------------------------------
    // Section 1: Lumen GI & OpenPBR (Header + 4 Checkboxes + 5 Sliders = 10 controls)
    // ------------------------------------------------------------------------
    {
        // Control 1: CollapsingHeader "Lumen GI & OpenPBR" toggle closed -> open
        driver.clickWidget(kWin, "Lumen GI & OpenPBR");
        auto hdrClosed = driver.findWidget(kWin, "Lumen GI & OpenPBR");
        REQUIRE(hdrClosed.has_value());
        REQUIRE_FALSE(hdrClosed->isOpened());
        driver.clickWidget(kWin, "Lumen GI & OpenPBR");
        auto hdrOpen = driver.findWidget(kWin, "Lumen GI & OpenPBR");
        REQUIRE(hdrOpen.has_value());
        REQUIRE(hdrOpen->isOpened());

        // Control 2: Hardware Ray Tracing checkbox (or disabled state when RT unsupported)
        if (ctx->supportsRayTracing()) {
            REQUIRE(ren->isRayTracingActive());
            driver.clickWidget(kWin, "Hardware Ray Tracing");
            driver.step(3);
            REQUIRE_FALSE(ren->isRayTracingActive());
            driver.clickWidget(kWin, "Hardware Ray Tracing");
            driver.step(3);
            REQUIRE(ren->isRayTracingActive());
        } else {
            auto rtBox = driver.findWidget(kWin, "Hardware Ray Tracing");
            REQUIRE(rtBox.has_value());
            REQUIRE(rtBox->isDisabled());
        }

        // Control 3: Screen-Space GI / SSR checkbox
        const bool initSSGI = ren->getGISettings().enableSSGI;
        driver.clickWidget(kWin, "Screen-Space GI / SSR");
        REQUIRE(ren->getGISettings().enableSSGI == !initSSGI);
        driver.clickWidget(kWin, "Screen-Space GI / SSR");
        REQUIRE(ren->getGISettings().enableSSGI == initSSGI);

        // Control 4: World Surface Cache checkbox
        const bool initCache = ren->getGISettings().enableSurfaceCache;
        driver.clickWidget(kWin, "World Surface Cache");
        REQUIRE(ren->getGISettings().enableSurfaceCache == !initCache);
        driver.clickWidget(kWin, "World Surface Cache");
        REQUIRE(ren->getGISettings().enableSurfaceCache == initCache);

        // Control 5: Spatiotemporal Denoiser checkbox
        const bool initDenoise = ren->getGISettings().enableDenoise;
        driver.clickWidget(kWin, "Spatiotemporal Denoiser");
        REQUIRE(ren->getGISettings().enableDenoise == !initDenoise);
        driver.clickWidget(kWin, "Spatiotemporal Denoiser");
        REQUIRE(ren->getGISettings().enableDenoise == initDenoise);

        // Control 6: Exposure slider (drag + Ctrl+Click + verified brightness increase in capture!)
        driver.setSliderByCtrlClick(kWin, "Exposure", "0.50");
        REQUIRE(ren->getGISettings().exposure == Approx(0.50f).margin(0.02f));
        driver.step(4);
        uint32_t w = 0, h = 0;
        std::vector<uint8_t> imgLowExp, imgHighExp;
        REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgLowExp));

        driver.dragSliderToNormalized(kWin, "Exposure", 0.85f);
        REQUIRE(ren->getGISettings().exposure > 2.5f);
        driver.setSliderByCtrlClick(kWin, "Exposure", "2.50");
        REQUIRE(ren->getGISettings().exposure == Approx(2.50f).margin(0.02f));
        driver.step(4);
        REQUIRE(ren->captureTonemappedRGBA8(*ctx, w, h, imgHighExp));

        auto meanRgb = [](const std::vector<uint8_t>& rgba) {
            double sum = 0.0;
            size_t count = 0;
            for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
                sum += rgba[i + 0] + rgba[i + 1] + rgba[i + 2];
                count += 3;
            }
            return count ? (sum / static_cast<double>(count)) : 0.0;
        };
        const double lowMean  = meanRgb(imgLowExp);
        const double highMean = meanRgb(imgHighExp);
        SPDLOG_INFO("GUI Render 2 Exposure 0.50 vs 2.50 mean RGB: {:.2f} -> {:.2f}", lowMean, highMean);
        REQUIRE(highMean > lowMean + 15.0);

        driver.setSliderByCtrlClick(kWin, "Exposure", "1.00");
        REQUIRE(ren->getGISettings().exposure == Approx(1.00f).margin(0.02f));

        // Control 7: GI Intensity slider
        driver.dragSliderToNormalized(kWin, "GI Intensity", 0.75f);
        REQUIRE(ren->getGISettings().giIntensity > 1.8f);
        driver.setSliderByCtrlClick(kWin, "GI Intensity", "1.00");
        REQUIRE(ren->getGISettings().giIntensity == Approx(1.00f).margin(0.02f));

        // Control 8: GI Bounces slider
        driver.setSliderByCtrlClick(kWin, "GI Bounces", "3");
        REQUIRE(ren->getGISettings().giBounceCount == 3u);
        driver.dragSliderToNormalized(kWin, "GI Bounces", 0.25f);
        REQUIRE(ren->getGISettings().giBounceCount <= 2u);

        // Control 9: Rays / Pixel slider
        driver.setSliderByCtrlClick(kWin, "Rays / Pixel", "2");
        REQUIRE(ren->getGISettings().raysPerPixel == 2u);
        driver.setSliderByCtrlClick(kWin, "Rays / Pixel", "1");
        REQUIRE(ren->getGISettings().raysPerPixel == 1u);

        // Control 10: Temporal Alpha slider
        driver.dragSliderToNormalized(kWin, "Temporal Alpha", 0.6f);
        REQUIRE(ren->getGISettings().temporalBlendAlpha > 0.20f);
        driver.setSliderByCtrlClick(kWin, "Temporal Alpha", "0.06");
        REQUIRE(ren->getGISettings().temporalBlendAlpha == Approx(0.06f).margin(0.01f));
    }

    // ------------------------------------------------------------------------
    // Section 2: Temporal Upscaling (TAAU + RCAS) (Header + 2 Combos + Checkbox + Slider = 5 controls)
    // ------------------------------------------------------------------------
    {
        // Control 11: CollapsingHeader "Temporal Upscaling (TAAU + RCAS)"
        driver.clickWidget(kWin, "Temporal Upscaling (TAAU + RCAS)");
        REQUIRE_FALSE(driver.findWidget(kWin, "Temporal Upscaling (TAAU + RCAS)")->isOpened());
        driver.clickWidget(kWin, "Temporal Upscaling (TAAU + RCAS)");
        REQUIRE(driver.findWidget(kWin, "Temporal Upscaling (TAAU + RCAS)")->isOpened());

        // Control 12: Upscaler Combo -> Builtin TAAU
        driver.selectComboItem(kWin, "Upscaler", "Builtin TAAU");
        driver.step(3);
        REQUIRE(ren->getUpscalerConfig().backend == UpscalerBackend::BuiltinTAAU);
        REQUIRE(ren->isUpscalerActive());

        // Control 13: Render Scale Combo -> 67% -> 50% -> 75% -> 100%
        driver.selectComboItem(kWin, "Render Scale", "67% (Quality)");
        driver.step(2);
        REQUIRE(ren->getUpscalerConfig().renderScale == Approx(0.67f));
        REQUIRE(ren->getInternalRenderExtent().width < static_cast<uint32_t>(kGuiWidth));

        driver.selectComboItem(kWin, "Render Scale", "50% (Performance)");
        driver.step(2);
        REQUIRE(ren->getUpscalerConfig().renderScale == Approx(0.50f));

        driver.selectComboItem(kWin, "Render Scale", "75% (Ultra Quality)");
        driver.step(2);
        REQUIRE(ren->getUpscalerConfig().renderScale == Approx(0.75f));

        driver.selectComboItem(kWin, "Render Scale", "100% (Native TAA)");
        driver.step(2);
        REQUIRE(ren->getUpscalerConfig().renderScale == Approx(1.00f));

        // Control 14: RCAS Sharpening checkbox
        const bool initRcas = ren->getUpscalerConfig().enableRCAS;
        driver.clickWidget(kWin, "RCAS Sharpening");
        REQUIRE(ren->getUpscalerConfig().enableRCAS == !initRcas);
        driver.clickWidget(kWin, "RCAS Sharpening");
        REQUIRE(ren->getUpscalerConfig().enableRCAS == initRcas);

        // Control 15: RCAS Sharpness slider
        driver.dragSliderToNormalized(kWin, "RCAS Sharpness", 0.70f);
        REQUIRE(ren->getUpscalerConfig().sharpness > 0.50f);
        driver.setSliderByCtrlClick(kWin, "RCAS Sharpness", "0.25");
        REQUIRE(ren->getUpscalerConfig().sharpness == Approx(0.25f).margin(0.02f));

        // Return Upscaler to Off (Native)
        driver.selectComboItem(kWin, "Upscaler", "Off (Native)");
        driver.step(3);
        REQUIRE_FALSE(ren->isUpscalerActive());
    }

    // ------------------------------------------------------------------------
    // Section 3: GPU Scalability & Hot-Reload (scrolled below fold -> REAL mouse wheel scrolling!)
    // (Header + 7 Checkboxes + Reload Shaders Now button = 9 controls; total = 24 controls!)
    // ------------------------------------------------------------------------
    {
        // Control 16: CollapsingHeader "GPU Scalability & Hot-Reload" (triggers real wheel scroll!)
        driver.clickWidget(kWin, "GPU Scalability & Hot-Reload");
        REQUIRE_FALSE(driver.findWidget(kWin, "GPU Scalability & Hot-Reload")->isOpened());
        driver.clickWidget(kWin, "GPU Scalability & Hot-Reload");
        REQUIRE(driver.findWidget(kWin, "GPU Scalability & Hot-Reload")->isOpened());

        // Verify the window actually scrolled downward using real mouse wheel events!
        ImGuiWindow* giWin = ImGui::FindWindowByName(kWin.c_str());
        REQUIRE(giWin != nullptr);

        // Control 17: GPU Frustum Culling (IndirectCount)
        const bool initCull = app.isGpuCullingEnabled();
        driver.clickWidget(kWin, "GPU Frustum Culling (IndirectCount)");
        driver.step(2);
        REQUIRE(app.isGpuCullingEnabled() == !initCull);
        driver.clickWidget(kWin, "GPU Frustum Culling (IndirectCount)");
        driver.step(2);
        REQUIRE(app.isGpuCullingEnabled() == initCull);

        // Control 18: GPU Compute Skinning (+ BLAS Refit)
        const bool initSkin = app.isGpuSkinningEnabled();
        driver.clickWidget(kWin, "GPU Compute Skinning (+ BLAS Refit)");
        driver.step(1);
        REQUIRE(app.isGpuSkinningEnabled() == !initSkin);
        driver.clickWidget(kWin, "GPU Compute Skinning (+ BLAS Refit)");
        driver.step(1);
        REQUIRE(app.isGpuSkinningEnabled() == initSkin);

        // Control 19: MaterialX Live G-Buffer Shaders
        const bool initMtlx = app.isMaterialXLiveShadersEnabled();
        driver.clickWidget(kWin, "MaterialX Live G-Buffer Shaders");
        driver.step(2);
        REQUIRE(app.isMaterialXLiveShadersEnabled() == !initMtlx);
        driver.clickWidget(kWin, "MaterialX Live G-Buffer Shaders");
        driver.step(2);
        REQUIRE(app.isMaterialXLiveShadersEnabled() == initMtlx);

        // Control 20: Volumetric 3D Raymarching
        const bool initVol = app.isVolumetricsEnabled();
        driver.clickWidget(kWin, "Volumetric 3D Raymarching");
        driver.step(2);
        REQUIRE(app.isVolumetricsEnabled() == !initVol);
        driver.clickWidget(kWin, "Volumetric 3D Raymarching");
        driver.step(2);
        REQUIRE(app.isVolumetricsEnabled() == initVol);

        // Control 21: Async Compute Queue
        const bool initAsync = app.isAsyncComputeEnabled();
        driver.clickWidget(kWin, "Async Compute Queue");
        driver.step(2);
        REQUIRE(app.isAsyncComputeEnabled() == !initAsync);
        driver.clickWidget(kWin, "Async Compute Queue");
        driver.step(2);
        REQUIRE(app.isAsyncComputeEnabled() == initAsync);

        // Control 22: Multi-Threaded Recording
        const bool initMt = app.isMultithreadedRecording();
        driver.clickWidget(kWin, "Multi-Threaded Recording");
        driver.step(2);
        REQUIRE(app.isMultithreadedRecording() == !initMt);
        driver.clickWidget(kWin, "Multi-Threaded Recording");
        driver.step(2);
        REQUIRE(app.isMultithreadedRecording() == initMt);

        // Control 23 & 24: Live Shader Hot-Reload Watcher checkbox + "Reload Shaders Now" button!
        namespace fs = std::filesystem;
        static std::atomic<uint64_t> hotTmpCnt{0};
        const fs::path tempShaderDir =
            fs::temp_directory_path() / ("usd_vk_gui_hotreload_" + std::to_string(++hotTmpCnt));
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

        ren->setShaderWatchDirectory(tempShaderDir);
        REQUIRE_FALSE(app.isShaderHotReloadEnabled());
        driver.clickWidget(kWin, "Live Shader Hot-Reload Watcher");
        driver.step(2);
        REQUIRE(app.isShaderHotReloadEnabled());
        REQUIRE(giWin->Scroll.y > 10.0f); // Confirmed real mouse wheel scroll reached the bottom!

        const uint32_t baseReloads = ren->getShaderReloadCount();
        const auto origTime = fs::last_write_time(watchedFrag);

        // 1. Automatic live file watcher: bump mtime + wait past the 250 ms poll interval (no button click)
        fs::last_write_time(watchedFrag, origTime + std::chrono::seconds(2));
        std::this_thread::sleep_for(std::chrono::milliseconds(280));
        driver.step(2);
        REQUIRE(ren->getShaderReloadCount() == baseReloads + 1u);
        REQUIRE(ren->getLastShaderReloadStatus().rfind("Reloaded OK", 0) == 0);

        // 2. Disable live watcher before testing the manual "Reload Shaders Now" button so
        //    slow software renderers (>250 ms/frame) cannot race the watcher against the click.
        driver.clickWidget(kWin, "Live Shader Hot-Reload Watcher");
        driver.step(1);
        REQUIRE_FALSE(app.isShaderHotReloadEnabled());

        // Touch valid shader and click REAL "Reload Shaders Now" button!
        fs::last_write_time(watchedFrag, origTime + std::chrono::seconds(4));
        driver.clickWidget(kWin, "Reload Shaders Now");
        driver.step(2);
        REQUIRE(ren->getShaderReloadCount() == baseReloads + 2u);
        REQUIRE(ren->getLastShaderReloadStatus().rfind("Reloaded OK", 0) == 0);

        // Corrupt GLSL -> click "Reload Shaders Now" -> error contained, renderer keeps drawing finite HDR!
        {
            std::ofstream ofs(watchedFrag, std::ios::binary | std::ios::trunc);
            ofs << originalSource << "\nINVALID_GLSL_SYNTAX_CHECK(@@@);\n";
        }
        fs::last_write_time(watchedFrag, origTime + std::chrono::seconds(6));
        driver.clickWidget(kWin, "Reload Shaders Now");
        driver.step(2);
        REQUIRE(ren->getShaderReloadCount() == baseReloads + 2u);
        REQUIRE(ren->getLastShaderReloadStatus().rfind("Error:", 0) == 0);

        // Restore valid GLSL -> click "Reload Shaders Now" -> clean recovery!
        {
            std::ofstream ofs(watchedFrag, std::ios::binary | std::ios::trunc);
            ofs << originalSource;
        }
        fs::last_write_time(watchedFrag, origTime + std::chrono::seconds(8));
        driver.clickWidget(kWin, "Reload Shaders Now");
        driver.step(2);
        REQUIRE(ren->getShaderReloadCount() == baseReloads + 3u);
        REQUIRE(ren->getLastShaderReloadStatus().rfind("Reloaded OK", 0) == 0);
    }

    // ------------------------------------------------------------------------
    // Composite ImGui Screenshot Verification (captureCompositeRGBA8 vs captureTonemappedRGBA8)
    // ------------------------------------------------------------------------
    {
        driver.clickViewCheckbox("Scene Outliner");
        driver.clickViewCheckbox("GPU Profiler & Telemetry");
        driver.step(4);

        // Verify ZERO overlap across all 4 open floating panels!
        GuiHumanDriver::requireNoWindowOverlap(
            {"Stats", "Scene Outliner", "Lumen GI Controls", "GPU Profiler & Telemetry"});

        uint32_t tonemapW = 0, tonemapH = 0;
        uint32_t compW = 0, compH = 0;
        std::vector<uint8_t> preUiRgba8;
        std::vector<uint8_t> compositeRgba8;
        REQUIRE(ren->captureTonemappedRGBA8(*ctx, tonemapW, tonemapH, preUiRgba8));
        REQUIRE(ren->captureCompositeRGBA8(*ctx, compW, compH, compositeRgba8));
        REQUIRE(compW == tonemapW);
        REQUIRE(compH == tonemapH);
        REQUIRE(compositeRgba8.size() == preUiRgba8.size());

        // Composite frame MUST differ clearly from pre-ImGui frame (real UI panels composited!)
        const float uiDiff = meanAbsDiffRGBA8(preUiRgba8, compositeRgba8);
        SPDLOG_INFO("GUI Render 2 Composite UI vs pre-UI meanAbsDiffRGBA8 = {:.4f}", uiDiff);
        REQUIRE(uiDiff > 0.02f);

        // Verify opaque alpha == 255 on composite output
        uint32_t nonOpaquePixels = 0u;
        for (size_t i = 3; i < compositeRgba8.size(); i += 4) {
            if (compositeRgba8[i] != 255u) {
                ++nonOpaquePixels;
            }
        }
        REQUIRE(nonOpaquePixels == 0u);

        // Save composite PNG to temp path and verify via stbi_load!
        namespace fs = std::filesystem;
        static std::atomic<uint64_t> pngTmpCnt{0};
        const fs::path pngDir =
            fs::temp_directory_path() / ("usd_vk_gui_composite_png_" + std::to_string(++pngTmpCnt));
        ScopedTempDir pngGuard(pngDir);
        const fs::path outPng = pngDir / "composite_ui.png";
        REQUIRE(ren->saveCompositeScreenshotPNG(*ctx, outPng));
        REQUIRE(fs::exists(outPng));
        REQUIRE(fs::file_size(outPng) > 1024u);

        int loadedW = 0, loadedH = 0, loadedCh = 0;
        unsigned char* pixels = stbi_load(outPng.string().c_str(), &loadedW, &loadedH, &loadedCh, 4);
        REQUIRE(pixels != nullptr);
        REQUIRE(loadedW == static_cast<int>(compW));
        REQUIRE(loadedH == static_cast<int>(compH));
        stbi_image_free(pixels);
    }

    REQUIRE(ctx->getValidationErrorCount() == 0u);
    driver.detachTracker();
    app.shutdown();
}
