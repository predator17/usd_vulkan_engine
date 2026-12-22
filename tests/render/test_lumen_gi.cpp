#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include "camera/camera.hpp"
#include "render/gi/gi_types.hpp"
#include "render/renderer.hpp"
#include "render/vulkan_context.hpp"
#include "render/vulkan_swapchain.hpp"
#include "scene/scene.hpp"
#include "ui/imgui_context.hpp"
#include "ui/imgui_renderer.hpp"
#include "ui/imgui_ui.hpp"

#include <GLFW/glfw3.h>
#include <glm/glm.hpp>
#include <spdlog/spdlog.h>
#include <tinyexr.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

using usd_vk::Camera;
using usd_vk::ImGuiContext;
using usd_vk::ImGuiRenderer;
using usd_vk::ImGuiUI;
using usd_vk::Renderer;
using usd_vk::Scene;
using usd_vk::SceneCamera;
using usd_vk::VulkanContext;
using usd_vk::VulkanSwapchain;

namespace {

constexpr uint32_t kTestWidth  = 1280u;
constexpr uint32_t kTestHeight = 720u;

std::filesystem::path getScreenshotDir() {
    std::filesystem::path dir;
    if (const char* envDir = std::getenv("USD_VK_TEST_SCREENSHOT_DIR");
        envDir != nullptr && envDir[0] != '\0') {
        dir = envDir;
    } else {
        std::error_code ec;
        const auto tmp = std::filesystem::temp_directory_path(ec);
        dir = ec ? std::filesystem::path("/tmp/usd_vk_lumen_gi_tests")
                 : (tmp / "usd_vk_lumen_gi_tests");
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

std::filesystem::path scenePath(const char* filename) {
    return std::filesystem::path(TEST_DATA_DIR) / "scenes" / filename;
}

struct HeadlessHarness {
    GLFWwindow* window = nullptr;
    VulkanContext context;
    Renderer renderer;
    Camera camera;
    float activeFovY = 45.0f;
    float activeNear = 0.05f;
    float activeFar  = 500.0f;
    bool glfwOwner   = false;

    bool init(bool forceDisableRT = false, uint32_t width = kTestWidth, uint32_t height = kTestHeight) {
        if (!glfwInit()) {
            return false;
        }
        glfwOwner = true;

        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);

        window = glfwCreateWindow(static_cast<int>(width), static_cast<int>(height),
                                  "LumenGI_Test", nullptr, nullptr);
        if (!window) {
            cleanup();
            return false;
        }

        if (!context.initialize(window, /*enableValidationLayers=*/true)) {
            cleanup();
            return false;
        }

        usd_vk::LumenGISettings settings{};
        settings.renderMode     = usd_vk::RenderMode::LumenGI;
        settings.debugView      = usd_vk::DebugView::Final;
        settings.tonemapMode    = usd_vk::TonemapMode::ACES;
        settings.forceDisableRT = forceDisableRT;
        renderer.setGISettings(settings);

        if (!renderer.initialize(context)) {
            cleanup();
            return false;
        }
        renderer.setCamera(&camera);
        return true;
    }

    void applySceneCamera(const Scene& scene, size_t camIndex = 0) {
        const auto& cams = scene.getCameras();
        if (cams.empty()) {
            camera.frameBounds(scene.getMinBounds(), scene.getMaxBounds(), 45.0f);
            activeFovY = 45.0f;
            activeNear = 0.05f;
            activeFar  = 500.0f;
            renderer.setCameraLens(activeFovY, activeNear, activeFar);
            return;
        }

        const size_t idx = std::min(camIndex, cams.size() - 1);
        const SceneCamera& cam = cams[idx];

        const glm::vec3 center = 0.5f * (scene.getMinBounds() + scene.getMaxBounds());
        float focusDist = glm::dot(center - cam.position, cam.forward);
        if (focusDist < 0.5f) {
            focusDist = std::max(glm::length(center - cam.position), 2.0f);
        }
        focusDist = std::clamp(focusDist, 0.5f, 100.0f);

        camera.setUp(cam.up);
        camera.setTarget(cam.position + cam.forward * focusDist);
        camera.setPosition(cam.position);

        activeFovY = std::clamp(std::max(cam.fovYDegrees, cam.fovXDegrees), 15.0f, 120.0f);
        activeNear = std::max(cam.nearClip, 0.01f);
        activeFar  = std::max(cam.farClip, 100.0f);
        renderer.setCameraLens(activeFovY, activeNear, activeFar);
        renderer.resetTemporalHistory();
    }

    glm::mat4 currentViewProj(uint32_t width, uint32_t height) const {
        const float aspect = static_cast<float>(width) / static_cast<float>(std::max(1u, height));
        return camera.getProjectionMatrix(aspect, activeFovY, activeNear, activeFar) *
               camera.getViewMatrix();
    }

    void renderFrames(uint32_t count, float timeSec = 0.0f) {
        for (uint32_t i = 0; i < count; ++i) {
            renderer.render(context, timeSec);
        }
        context.waitIdle();
    }

    void cleanup() {
        if (context.isInitialized()) {
            context.waitIdle();
            renderer.cleanup(context);
            context.shutdown();
        }
        if (window) {
            glfwDestroyWindow(window);
            window = nullptr;
        }
        if (glfwOwner) {
            glfwTerminate();
            glfwOwner = false;
        }
    }

    ~HeadlessHarness() { cleanup(); }
};

struct ImageStats {
    glm::vec3 mean{0.0f};
    glm::vec3 stddev{0.0f};
    glm::vec3 maxVal{0.0f};
    float meanLuminance = 0.0f;
    float lumaStddev    = 0.0f;
    uint32_t sampleCount = 0;
    uint32_t nonFiniteCount = 0;
};

float luminance(const glm::vec3& c) {
    return 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b;
}

ImageStats analyzeRect(const std::vector<float>& rgba,
                       uint32_t width,
                       uint32_t height,
                       uint32_t x0,
                       uint32_t y0,
                       uint32_t x1,
                       uint32_t y1) {
    ImageStats s{};
    x0 = std::min(x0, width);
    x1 = std::min(x1, width);
    y0 = std::min(y0, height);
    y1 = std::min(y1, height);
    if (x1 <= x0 || y1 <= y0) {
        return s;
    }

    glm::dvec3 sum(0.0);
    glm::dvec3 sumSq(0.0);
    double lumaSum = 0.0;
    double lumaSumSq = 0.0;

    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
            const size_t idx = (static_cast<size_t>(y) * width + x) * 4u;
            const float r = rgba[idx + 0];
            const float g = rgba[idx + 1];
            const float b = rgba[idx + 2];
            if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
                ++s.nonFiniteCount;
                continue;
            }
            const glm::vec3 c(r, g, b);
            sum += glm::dvec3(c);
            sumSq += glm::dvec3(c) * glm::dvec3(c);
            s.maxVal = glm::max(s.maxVal, c);
            const double l = static_cast<double>(luminance(c));
            lumaSum += l;
            lumaSumSq += l * l;
            ++s.sampleCount;
        }
    }

    if (s.sampleCount > 0) {
        const double invN = 1.0 / static_cast<double>(s.sampleCount);
        const glm::dvec3 meanD = sum * invN;
        const glm::dvec3 varD  = glm::max(sumSq * invN - meanD * meanD, glm::dvec3(0.0));
        s.mean   = glm::vec3(meanD);
        s.stddev = glm::vec3(std::sqrt(varD.x), std::sqrt(varD.y), std::sqrt(varD.z));

        const double meanL = lumaSum * invN;
        const double varL  = std::max(lumaSumSq * invN - meanL * meanL, 0.0);
        s.meanLuminance = static_cast<float>(meanL);
        s.lumaStddev    = static_cast<float>(std::sqrt(varL));
    }
    return s;
}

bool projectWorldToPixel(const glm::mat4& viewProj,
                         const glm::vec3& worldPos,
                         uint32_t width,
                         uint32_t height,
                         int& outX,
                         int& outY) {
    const glm::vec4 clip = viewProj * glm::vec4(worldPos, 1.0f);
    if (clip.w <= 1e-4f) {
        return false;
    }
    const glm::vec3 ndc = glm::vec3(clip) / clip.w;
    if (ndc.x < -1.0f || ndc.x > 1.0f || ndc.y < -1.0f || ndc.y > 1.0f || ndc.z < 0.0f || ndc.z > 1.0f) {
        return false;
    }
    outX = static_cast<int>(std::round((ndc.x * 0.5f + 0.5f) * static_cast<float>(width - 1)));
    outY = static_cast<int>(std::round((ndc.y * 0.5f + 0.5f) * static_cast<float>(height - 1)));
    return true;
}

ImageStats sampleWorldROI(const std::vector<float>& rgba,
                          uint32_t width,
                          uint32_t height,
                          const glm::mat4& viewProj,
                          const glm::vec3& worldPos,
                          int halfRadiusPx = 14) {
    int cx = 0;
    int cy = 0;
    REQUIRE(projectWorldToPixel(viewProj, worldPos, width, height, cx, cy));
    const uint32_t x0 = static_cast<uint32_t>(std::max(0, cx - halfRadiusPx));
    const uint32_t y0 = static_cast<uint32_t>(std::max(0, cy - halfRadiusPx));
    const uint32_t x1 = static_cast<uint32_t>(std::min(static_cast<int>(width), cx + halfRadiusPx + 1));
    const uint32_t y1 = static_cast<uint32_t>(std::min(static_cast<int>(height), cy + halfRadiusPx + 1));
    return analyzeRect(rgba, width, height, x0, y0, x1, y1);
}

} // namespace

// ============================================================================
// Test 1: Scene 01 — Cornell Box Hybrid RT Lumen GI Radiometric Verification
// ============================================================================

TEST_CASE("Lumen GI Scene 01: Cornell Box color bleeding, reflections & bounce energy", "[lumen_gi][scene01]") {
    HeadlessHarness h;
    REQUIRE(h.init(/*forceDisableRT=*/false));
    REQUIRE(h.renderer.isRayTracingActive());

    Scene scene;
    REQUIRE(scene.load(scenePath("01_cornell_box_gi.usda").string()));
    h.renderer.setScene(&scene);
    h.applySceneCamera(scene, 0);

    // Converge multi-bounce Surface Cache + Temporal Gather
    h.renderFrames(32, 0.0f);

    uint32_t w = 0, hgt = 0;
    std::vector<float> hdrGI;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrGI));
    REQUIRE(w == kTestWidth);
    REQUIRE(hgt == kTestHeight);

    const ImageStats fullGI = analyzeRect(hdrGI, w, hgt, 0, 0, w, hgt);
    REQUIRE(fullGI.nonFiniteCount == 0);
    REQUIRE(fullGI.meanLuminance > 0.05f);

    // Save 1280x720 PNG visual inspection screenshot
    REQUIRE(h.renderer.saveScreenshotPNG(h.context, getScreenshotDir() / "scene01_cornell_box_gi.png"));

    const glm::mat4 vp = h.currentViewProj(w, hgt);

    // 1. Red indirect wall bleed onto white floor / ceiling near left red wall (x = -1.0)
    const ImageStats nearRedFloor = sampleWorldROI(hdrGI, w, hgt, vp, glm::vec3(-0.82f, 0.01f, 0.15f), 16);
    const ImageStats nearRedCeil  = sampleWorldROI(hdrGI, w, hgt, vp, glm::vec3(-0.78f, 1.99f, -0.20f), 16);
    SPDLOG_INFO("Scene01 NearRedFloor RGB=({:.4f},{:.4f},{:.4f}) NearRedCeil RGB=({:.4f},{:.4f},{:.4f})",
                nearRedFloor.mean.r, nearRedFloor.mean.g, nearRedFloor.mean.b,
                nearRedCeil.mean.r, nearRedCeil.mean.g, nearRedCeil.mean.b);
    CHECK(nearRedFloor.mean.r > nearRedFloor.mean.b * 1.15f);
    CHECK(nearRedCeil.mean.r  > nearRedCeil.mean.g * 1.15f);
    CHECK(nearRedCeil.mean.r  > nearRedCeil.mean.b);

    // 2. Green indirect wall bleed onto white floor / ceiling near right green wall (x = +1.0)
    const ImageStats nearGreenFloor = sampleWorldROI(hdrGI, w, hgt, vp, glm::vec3(0.82f, 0.01f, -0.30f), 16);
    const ImageStats nearGreenCeil  = sampleWorldROI(hdrGI, w, hgt, vp, glm::vec3(0.78f, 1.99f, 0.25f), 16);
    SPDLOG_INFO("Scene01 NearGreenFloor RGB=({:.4f},{:.4f},{:.4f}) NearGreenCeil RGB=({:.4f},{:.4f},{:.4f})",
                nearGreenFloor.mean.r, nearGreenFloor.mean.g, nearGreenFloor.mean.b,
                nearGreenCeil.mean.r, nearGreenCeil.mean.g, nearGreenCeil.mean.b);
    CHECK(nearGreenFloor.mean.g > nearGreenFloor.mean.r * 1.08f);
    CHECK(nearGreenCeil.mean.g  > nearGreenCeil.mean.r * 1.12f);

    // 3. Blue emissive side strip bounce onto nearby back wall (panel at (0.96, 1.35, -0.55))
    const ImageStats nearBlueBack = sampleWorldROI(hdrGI, w, hgt, vp, glm::vec3(0.75f, 1.35f, -0.99f), 14);
    SPDLOG_INFO("Scene01 NearBlueEmissiveBack RGB=({:.4f},{:.4f},{:.4f})",
                nearBlueBack.mean.r, nearBlueBack.mean.g, nearBlueBack.mean.b);
    CHECK(nearBlueBack.mean.b > nearBlueBack.mean.r * 1.08f);

    // 4. Chrome sphere vs Diffuse sphere specular reflection contrast
    // Left flank of mirror chrome sphere reflects the bright red wall, while its center pole
    // reflects the dark open front of the Cornell box; diffuse sphere shows smooth Lambertian GI.
    const ImageStats chromeRedFlank = sampleWorldROI(hdrGI, w, hgt, vp, glm::vec3(-0.62f, 0.34f, 0.45f), 10);
    const ImageStats chromeCenter   = sampleWorldROI(hdrGI, w, hgt, vp, glm::vec3(-0.42f, 0.26f, 0.45f), 10);
    const ImageStats diffuseROI     = sampleWorldROI(hdrGI, w, hgt, vp, glm::vec3(0.35f, 0.98f, 0.25f), 22);
    SPDLOG_INFO("Scene01 ChromeFlank RGB=({:.4f},{:.4f},{:.4f}) ChromeCenter Lum={:.4f} | Diffuse mean=({:.4f},{:.4f},{:.4f}) Lum={:.4f}",
                chromeRedFlank.mean.r, chromeRedFlank.mean.g, chromeRedFlank.mean.b,
                chromeCenter.meanLuminance,
                diffuseROI.mean.r, diffuseROI.mean.g, diffuseROI.mean.b, diffuseROI.meanLuminance);
    CHECK(chromeRedFlank.mean.r > 0.15f);
    CHECK(chromeRedFlank.meanLuminance > 0.04f);
    CHECK(chromeRedFlank.mean.r > chromeRedFlank.mean.b * 2.0f);
    CHECK(chromeRedFlank.meanLuminance > chromeCenter.meanLuminance * 5.0f);
    CHECK(diffuseROI.meanLuminance > 0.10f);

    // 5. Compare LumenGI vs DirectLighting-only on ceiling (receives zero direct light from downward CeilingRectLight!)
    h.renderer.setDebugView(usd_vk::DebugView::DirectLighting);
    h.renderFrames(4, 0.0f);
    std::vector<float> hdrDirect;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrDirect));

    const ImageStats ceilDirect = sampleWorldROI(hdrDirect, w, hgt, vp, glm::vec3(-0.65f, 1.99f, -0.45f), 16);
    const ImageStats ceilGI     = sampleWorldROI(hdrGI,     w, hgt, vp, glm::vec3(-0.65f, 1.99f, -0.45f), 16);
    SPDLOG_INFO("Scene01 CeilingBounce: GI Lum={:.4f} vs DirectOnly Lum={:.4f}",
                ceilGI.meanLuminance, ceilDirect.meanLuminance);
    CHECK(ceilGI.meanLuminance > ceilDirect.meanLuminance + 0.05f);

    REQUIRE(h.context.getValidationErrorCount() == 0);
}

// ============================================================================
// Test 2: Scene 02 — OpenPBR v1.1.2 8x6 Calibration Matrix
// ============================================================================

TEST_CASE("Lumen GI Scene 02: OpenPBR 8x6 lobe calibration & HDR emission", "[lumen_gi][scene02]") {
    HeadlessHarness h;
    REQUIRE(h.init(/*forceDisableRT=*/false));

    Scene scene;
    REQUIRE(scene.load(scenePath("02_openpbr_calibration_matrix.usda").string()));
    h.renderer.setScene(&scene);
    h.applySceneCamera(scene, 0);

    h.renderFrames(24, 0.0f);

    uint32_t w = 0, hgt = 0;
    std::vector<float> hdr;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdr));

    const ImageStats full = analyzeRect(hdr, w, hgt, 0, 0, w, hgt);
    REQUIRE(full.nonFiniteCount == 0);
    REQUIRE(full.meanLuminance > 0.02f);

    REQUIRE(h.renderer.saveScreenshotPNG(h.context, getScreenshotDir() / "scene02_openpbr_matrix.png"));

    const glm::mat4 vp = h.currentViewProj(w, hgt);

    // Sample all 8 rows x 6 columns (grid at x = -3 + 1.2*c, y = 1.2*r, z = 0.25 front of sphere)
    ImageStats grid[8][6];
    for (int r = 0; r < 8; ++r) {
        for (int c = 0; c < 6; ++c) {
            const glm::vec3 pos(-3.0f + 1.2f * static_cast<float>(c),
                                1.2f * static_cast<float>(r),
                                0.30f);
            grid[r][c] = sampleWorldROI(hdr, w, hgt, vp, pos, 10);
            REQUIRE(grid[r][c].nonFiniteCount == 0);
            REQUIRE(grid[r][c].sampleCount > 0);
        }
        SPDLOG_INFO("Scene02 Row {}: C0_Lum={:.4f} C2_Lum={:.4f} C5_Lum={:.4f} C5_Max={:.4f}",
                    r, grid[r][0].meanLuminance, grid[r][2].meanLuminance,
                    grid[r][5].meanLuminance, std::max({grid[r][5].maxVal.r, grid[r][5].maxVal.g, grid[r][5].maxVal.b}));
    }

    // Row 7: HDR Emission ramps up well above 1.0 linear radiance
    CHECK(grid[7][5].meanLuminance > 5.0f);
    CHECK(grid[7][5].meanLuminance > grid[7][3].meanLuminance);
    CHECK(grid[7][3].meanLuminance > grid[7][1].meanLuminance);
    CHECK(grid[7][1].meanLuminance > grid[7][0].meanLuminance);

    // Every non-emissive row (R0..R6) must be visibly lit and show measurable column variation
    for (int r = 0; r < 7; ++r) {
        float minL = 1e9f, maxL = 0.0f;
        glm::vec3 minC(1e9f), maxC(0.0f);
        for (int c = 0; c < 6; ++c) {
            minL = std::min(minL, grid[r][c].meanLuminance);
            maxL = std::max(maxL, grid[r][c].meanLuminance);
            minC = glm::min(minC, grid[r][c].mean);
            maxC = glm::max(maxC, grid[r][c].mean);
        }
        CHECK(maxL > 0.02f);
        CHECK(glm::length(maxC - minC) > 0.005f);
    }

    REQUIRE(h.context.getValidationErrorCount() == 0);
}

// ============================================================================
// Test 3: Scene 03 — MaterialX NodeGraph Procedural Showcase
// ============================================================================

TEST_CASE("Lumen GI Scene 03: Procedural MaterialX showcase spatial variance", "[lumen_gi][scene03]") {
    HeadlessHarness h;
    REQUIRE(h.init(/*forceDisableRT=*/false));

    Scene scene;
    REQUIRE(scene.load(scenePath("03_materialx_nodegraph_showcase.usda").string()));
    h.renderer.setScene(&scene);
    h.applySceneCamera(scene, 0);

    h.renderFrames(24, 0.0f);

    const usd_vk::LumenGIStats stats = h.renderer.getGIStats();
    SPDLOG_INFO("Scene03 Stats: materials={}, proceduralMtlX={}, textures={}, blas={}",
                stats.materialCount, stats.proceduralMaterialCount, stats.textureCount, stats.blasCount);
    REQUIRE(stats.proceduralMaterialCount >= 4u);

    uint32_t w = 0, hgt = 0;
    std::vector<float> hdr;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdr));

    const ImageStats full = analyzeRect(hdr, w, hgt, 0, 0, w, hgt);
    REQUIRE(full.nonFiniteCount == 0);
    REQUIRE(full.meanLuminance > 0.02f);

    REQUIRE(h.renderer.saveScreenshotPNG(h.context, getScreenshotDir() / "scene03_materialx_showcase.png"));

    // Verify all 4 pedestals (Checker, Marble Noise, Brushed Metal Normal, Layered Patina Copper)
    // exhibit measurable spatial texture/shading variance (not flat solid colors)
    const glm::mat4 vp = h.currentViewProj(w, hgt);
    const float pedestalXs[4] = {-3.0f, -1.0f, 1.0f, 3.0f};
    for (int i = 0; i < 4; ++i) {
        const glm::vec3 cubePos(pedestalXs[i] - 0.22f, 0.45f, 0.35f);
        const glm::vec3 spherePos(pedestalXs[i] + 0.24f, 0.82f, 0.10f);
        const ImageStats cubeStats   = sampleWorldROI(hdr, w, hgt, vp, cubePos, 20);
        const ImageStats sphereStats = sampleWorldROI(hdr, w, hgt, vp, spherePos, 20);
        const float combinedStd = cubeStats.lumaStddev + sphereStats.lumaStddev;
        SPDLOG_INFO("Scene03 Pedestal {}: cubeMeanL={:.4f} std={:.4f} | sphereMeanL={:.4f} std={:.4f}",
                    i, cubeStats.meanLuminance, cubeStats.lumaStddev,
                    sphereStats.meanLuminance, sphereStats.lumaStddev);
        CHECK(cubeStats.meanLuminance + sphereStats.meanLuminance > 0.04f);
        CHECK(combinedStd > 0.015f);
    }

    REQUIRE(h.context.getValidationErrorCount() == 0);
}

// ============================================================================
// Test 4: Scene 05 — Alcove Indirect Bounce, Thin-Wall Zero-Leak & Dynamic GI
// ============================================================================

TEST_CASE("Lumen GI Scene 05: Alcove indirect GI, thin-wall zero-leak & dynamic beacon", "[lumen_gi][scene05]") {
    HeadlessHarness h;
    REQUIRE(h.init(/*forceDisableRT=*/false));
    REQUIRE(h.renderer.isRayTracingActive());

    Scene scene;
    REQUIRE(scene.load(scenePath("05_lumen_gi_alcove_corridor.usda").string()));
    h.renderer.setScene(&scene);

    // --- Part A: Camera 0 (Cam_AlcoveIndirect, t = 0s) — Indirect-Only Warm Bounce ---
    scene.updateAnimationAtTimeCode(0.0);
    h.applySceneCamera(scene, 0);
    h.renderFrames(36, 0.0f);

    uint32_t w = 0, hgt = 0;
    std::vector<float> hdrAlcoveT0;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrAlcoveT0));
    const ImageStats alcoveT0Full = analyzeRect(hdrAlcoveT0, w, hgt, 0, 0, w, hgt);
    REQUIRE(alcoveT0Full.nonFiniteCount == 0);

    REQUIRE(h.renderer.saveScreenshotPNG(h.context, getScreenshotDir() / "scene05_lumen_alcove.png"));

    const glm::mat4 vpAlcove = h.currentViewProj(w, hgt);
    const ImageStats alcoveSphereT0 = sampleWorldROI(hdrAlcoveT0, w, hgt, vpAlcove, glm::vec3(9.2f, 1.0f, 1.5f), 28);
    SPDLOG_INFO("Scene05 Alcove t=0: fullLum={:.4f}, sphereRGB=({:.4f},{:.4f},{:.4f}) lum={:.4f}",
                alcoveT0Full.meanLuminance,
                alcoveSphereT0.mean.r, alcoveSphereT0.mean.g, alcoveSphereT0.mean.b,
                alcoveSphereT0.meanLuminance);
    CHECK(alcoveT0Full.meanLuminance > 0.005f);
    CHECK(alcoveSphereT0.meanLuminance > 0.005f);

    // --- Part B: Camera 2 (Cam_SealedChamber) — Zero Thin-Wall Light Leak Across 0.10m Wall ---
    REQUIRE(scene.getCameraCount() >= 3u);
    h.applySceneCamera(scene, 2);
    h.renderFrames(20, 0.0f);

    std::vector<float> hdrSealed;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrSealed));
    const ImageStats sealedStats = analyzeRect(hdrSealed, w, hgt, 0, 0, w, hgt);
    REQUIRE(sealedStats.nonFiniteCount == 0);
    SPDLOG_INFO("Scene05 SealedChamber (0.10m thin-wall vs 8000-nit panel): meanRGB=({:.6f},{:.6f},{:.6f}) meanLum={:.6f} max=({:.5f},{:.5f},{:.5f})",
                sealedStats.mean.r, sealedStats.mean.g, sealedStats.mean.b,
                sealedStats.meanLuminance,
                sealedStats.maxVal.r, sealedStats.maxVal.g, sealedStats.maxVal.b);
    CHECK(sealedStats.meanLuminance < 0.005f);

    // --- Part C: Dynamic GI Animation (t = 60 frames = 2.5s, Cyan MovingBeacon enters alcove!) ---
    h.applySceneCamera(scene, 0);
    scene.updateAnimationAtTimeCode(60.0);
    h.renderFrames(32, 2.5f);

    std::vector<float> hdrAlcoveT60;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrAlcoveT60));
    const ImageStats alcoveT60Full  = analyzeRect(hdrAlcoveT60, w, hgt, 0, 0, w, hgt);
    const ImageStats alcoveSphereT60 = sampleWorldROI(hdrAlcoveT60, w, hgt, vpAlcove, glm::vec3(9.2f, 1.0f, 1.5f), 28);
    REQUIRE(alcoveT60Full.nonFiniteCount == 0);
    SPDLOG_INFO("Scene05 Alcove t=60f (MovingBeacon): fullLum={:.4f}, sphereRGB=({:.4f},{:.4f},{:.4f}) lum={:.4f}",
                alcoveT60Full.meanLuminance,
                alcoveSphereT60.mean.r, alcoveSphereT60.mean.g, alcoveSphereT60.mean.b,
                alcoveSphereT60.meanLuminance);

    // Moving 5000-nit cyan beacon at (8.5, 1.6, 0.9) produces dramatic radiance & cyan shift
    CHECK(alcoveT60Full.meanLuminance > alcoveT0Full.meanLuminance * 1.5f);
    CHECK(alcoveSphereT60.mean.b > alcoveSphereT0.mean.b + 0.05f);

    REQUIRE(h.context.getValidationErrorCount() == 0);
}

// ============================================================================
// Test 5: Non-RT Fallback Mode (--no-rt / forceDisableRT = true)
// ============================================================================

TEST_CASE("Lumen GI Non-RT Fallback: Clean SSGI + analytical OpenPBR with zero validation errors", "[lumen_gi][fallback]") {
    HeadlessHarness h;
    REQUIRE(h.init(/*forceDisableRT=*/true));
    REQUIRE_FALSE(h.renderer.isRayTracingActive());

    Scene scene;
    REQUIRE(scene.load(scenePath("01_cornell_box_gi.usda").string()));
    h.renderer.setScene(&scene);
    h.applySceneCamera(scene, 0);

    h.renderFrames(12, 0.0f);

    uint32_t w = 0, hgt = 0;
    std::vector<float> hdr;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdr));

    const ImageStats full = analyzeRect(hdr, w, hgt, 0, 0, w, hgt);
    SPDLOG_INFO("Non-RT Fallback Scene01: meanRGB=({:.4f},{:.4f},{:.4f}) meanLum={:.4f} nonFinite={}",
                full.mean.r, full.mean.g, full.mean.b, full.meanLuminance, full.nonFiniteCount);
    REQUIRE(full.nonFiniteCount == 0);
    REQUIRE(full.meanLuminance > 0.03f);
    REQUIRE(h.context.getValidationErrorCount() == 0);
}

// ============================================================================
// Test 6: Outward Front Normals, Negative-Scale Winding, UsdSkel Normals & USDZ Textures
// ============================================================================

TEST_CASE("Lumen GI Regression: Outward front normals, mirrored transforms, UsdSkel normals & USDZ textures", "[lumen_gi][normals][regression]") {
    HeadlessHarness h;
    REQUIRE(h.init(/*forceDisableRT=*/false));

    // --- Part A: Closed sphere outward normal directions (catches Y-flip / frontFace / winding bugs) ---
    {
        Scene scene;
        REQUIRE(scene.load(scenePath("01_cornell_box_gi.usda").string()));
        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::Normals);
        h.applySceneCamera(scene, 0);
        h.renderFrames(4, 0.0f);

        uint32_t w = 0, hgt = 0;
        std::vector<float> hdrNormals;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrNormals));
        const glm::mat4 vp = h.currentViewProj(w, hgt);

        // DiffuseSphere sits at (0.35, 0.86, 0.25) with radius 0.26
        auto decodeN = [](const glm::vec3& rgb) { return rgb * 2.0f - glm::vec3(1.0f); };
        const glm::vec3 nFront = decodeN(sampleWorldROI(hdrNormals, w, hgt, vp, glm::vec3(0.35f, 0.86f, 0.51f), 4).mean);
        const glm::vec3 nTop   = decodeN(sampleWorldROI(hdrNormals, w, hgt, vp, glm::vec3(0.35f, 1.09f, 0.35f), 4).mean);
        const glm::vec3 nRight = decodeN(sampleWorldROI(hdrNormals, w, hgt, vp, glm::vec3(0.58f, 0.86f, 0.35f), 4).mean);
        const glm::vec3 nLeft  = decodeN(sampleWorldROI(hdrNormals, w, hgt, vp, glm::vec3(0.12f, 0.86f, 0.35f), 4).mean);
        const glm::vec3 nBot   = decodeN(sampleWorldROI(hdrNormals, w, hgt, vp, glm::vec3(0.35f, 0.63f, 0.35f), 4).mean);

        SPDLOG_INFO("Normals Regression Sphere: front=({:.2f},{:.2f},{:.2f}) top=({:.2f},{:.2f},{:.2f}) right=({:.2f},{:.2f},{:.2f}) left=({:.2f},{:.2f},{:.2f})",
                    nFront.x, nFront.y, nFront.z, nTop.x, nTop.y, nTop.z,
                    nRight.x, nRight.y, nRight.z, nLeft.x, nLeft.y, nLeft.z);

        CHECK(nFront.z > 0.85f);
        CHECK(nTop.y   > 0.55f);
        CHECK(nRight.x > 0.55f);
        CHECK(nLeft.x  < -0.55f);
        CHECK(nBot.y   < -0.55f);
    }

    // --- Part B: Negative-determinant mirrored closed cube must still output outward +Z front normal ---
    {
        const std::filesystem::path tmpUsda = getScreenshotDir() / "test_mirrored_box.usda";
        {
            std::ofstream ofs(tmpUsda);
            ofs << "#usda 1.0\n"
                   "(\n"
                   "    defaultPrim = \"World\"\n"
                   "    metersPerUnit = 1.0\n"
                   "    upAxis = \"Y\"\n"
                   ")\n"
                   "def Xform \"World\" {\n"
                   "    def Mesh \"MirroredBox\" {\n"
                   "        int[] faceVertexCounts = [4, 4, 4, 4, 4, 4]\n"
                   "        int[] faceVertexIndices = [0,1,2,3, 4,5,6,7, 8,9,10,11, 12,13,14,15, 16,17,18,19, 20,21,22,23]\n"
                   "        point3f[] points = [(-1,-1,1),(1,-1,1),(1,1,1),(-1,1,1), (1,-1,-1),(-1,-1,-1),(-1,1,-1),(1,1,-1), (-1,1,1),(1,1,1),(1,1,-1),(-1,1,-1), (-1,-1,-1),(1,-1,-1),(1,-1,1),(-1,-1,1), (1,-1,1),(1,-1,-1),(1,1,-1),(1,1,1), (-1,-1,-1),(-1,-1,1),(-1,1,1),(-1,1,-1)]\n"
                   "        normal3f[] normals = [(0,0,1),(0,0,1),(0,0,1),(0,0,1), (0,0,-1),(0,0,-1),(0,0,-1),(0,0,-1), (0,1,0),(0,1,0),(0,1,0),(0,1,0), (0,-1,0),(0,-1,0),(0,-1,0),(0,-1,0), (1,0,0),(1,0,0),(1,0,0),(1,0,0), (-1,0,0),(-1,0,0),(-1,0,0),(-1,0,0)] (interpolation = \"vertex\")\n"
                   "        float3 xformOp:scale = (-1, 1, 1)\n"
                   "        uniform token[] xformOpOrder = [\"xformOp:scale\"]\n"
                   "    }\n"
                   "}\n";
        }

        Scene scene;
        REQUIRE(scene.load(tmpUsda.string()));
        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::Normals);
        h.camera.setUp(glm::vec3(0.0f, 1.0f, 0.0f));
        h.camera.setTarget(glm::vec3(0.0f, 0.0f, 0.0f));
        h.camera.setPosition(glm::vec3(0.0f, 0.0f, 4.0f));
        h.activeFovY = 45.0f;
        h.activeNear = 0.05f;
        h.activeFar  = 100.0f;
        h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);
        h.renderFrames(4, 0.0f);

        uint32_t w = 0, hgt = 0;
        std::vector<float> hdrNormals;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrNormals));
        const glm::mat4 vp = h.currentViewProj(w, hgt);
        const glm::vec3 nFront = sampleWorldROI(hdrNormals, w, hgt, vp, glm::vec3(0.0f, 0.0f, 1.0f), 10).mean * 2.0f - glm::vec3(1.0f);
        SPDLOG_INFO("Normals Regression MirroredBox front=({:.3f},{:.3f},{:.3f})", nFront.x, nFront.y, nFront.z);
        CHECK(nFront.z > 0.95f);

        std::error_code ec;
        std::filesystem::remove(tmpUsda, ec);
    }

    // --- Part C: UsdSkel primvars:normals skinning & USDZ embedded texture loading ---
    const std::filesystem::path brainstemPath =
        std::filesystem::path(TEST_DATA_DIR) / "external/usd-wg-assets/test_assets/USDZ/BrainStem/BrainStem.usdz";
    if (std::filesystem::exists(brainstemPath)) {
        Scene scene;
        REQUIRE(scene.load(brainstemPath.string()));
        size_t alignedTris = 0;
        size_t totalTris   = 0;
        for (const auto& mesh : scene.getMeshes()) {
            const auto& v = mesh.vertices;
            const auto& n = mesh.normals;
            const auto& idx = mesh.indices;
            for (size_t t = 0; t + 2 < idx.size(); t += 3) {
                const uint32_t i0 = idx[t], i1 = idx[t + 1], i2 = idx[t + 2];
                if (i0 >= v.size() || i1 >= v.size() || i2 >= v.size()) continue;
                const glm::vec3 faceN = glm::cross(v[i1] - v[i0], v[i2] - v[i0]);
                if (glm::dot(faceN, faceN) < 1e-12f) continue;
                const glm::vec3 avgN = n[i0] + n[i1] + n[i2];
                ++totalTris;
                if (glm::dot(faceN, avgN) > 0.0f) {
                    ++alignedTris;
                }
            }
        }
        REQUIRE(totalTris > 1000u);
        const double alignRatio = static_cast<double>(alignedTris) / static_cast<double>(totalTris);
        SPDLOG_INFO("BrainStem Skinned Normal Alignment: {}/{} ({:.2f}%)", alignedTris, totalTris, alignRatio * 100.0);
        CHECK(alignRatio > 0.97);
    }

    const std::filesystem::path cesiumPath =
        std::filesystem::path(TEST_DATA_DIR) / "external/usd-wg-assets/test_assets/USDZ/CesiumMan/CesiumMan.usdz";
    if (std::filesystem::exists(cesiumPath)) {
        Scene scene;
        REQUIRE(scene.load(cesiumPath.string()));
        REQUIRE(scene.getMaterialCount() >= 1u);
        REQUIRE_FALSE(scene.getMaterials()[0].baseColorTexture.empty());
        REQUIRE(scene.findEmbeddedAsset(scene.getMaterials()[0].baseColorTexture) != nullptr);

        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::Albedo);
        h.applySceneCamera(scene, 0);
        h.renderFrames(4, 0.0f);

        const usd_vk::LumenGIStats stats = h.renderer.getGIStats();
        CHECK(stats.textureCount >= 5u); // 4 defaults + embedded CesiumMan_img0.jpg

        uint32_t w = 0, hgt = 0;
        std::vector<float> hdrAlbedo;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrAlbedo));
        // Count pixels showing chromatic texture detail (green/blue Cesium stripes & logo, not flat grey)
        uint32_t chromaticPixels = 0;
        uint32_t brightPixels    = 0;
        for (size_t i = 0; i + 3 < hdrAlbedo.size(); i += 4) {
            const float r = hdrAlbedo[i + 0];
            const float g = hdrAlbedo[i + 1];
            const float b = hdrAlbedo[i + 2];
            const float maxC = std::max({r, g, b});
            const float minC = std::min({r, g, b});
            if (maxC > 0.5f) ++brightPixels;
            if (maxC - minC > 0.15f) ++chromaticPixels;
        }
        SPDLOG_INFO("CesiumMan USDZ Albedo Texture: brightPx={} chromaticPx={}", brightPixels, chromaticPixels);
        CHECK(brightPixels > 5000u);
        CHECK(chromaticPixels > 1500u);
    }

    REQUIRE(h.context.getValidationErrorCount() == 0);
}

// ============================================================================
// Test 7: Exact Autodesk Maya Viewport Camera Controls (Math + Rendered Pixels)
// ============================================================================

TEST_CASE("Maya Viewport Controls: Exact Tumble, Track/Pan, Dolly/Zoom math and visual pixel verification",
          "[lumen_gi][camera][maya]") {
    // --- Part A: Pure mathematical verification of Maya sign conventions & clamping ---
    {
        Camera cam;
        cam.setViewportSize(1280u, 720u);
        cam.setUp(glm::vec3(0.0f, 1.0f, 0.0f));
        cam.setTarget(glm::vec3(0.0f, 0.0f, 0.0f));
        cam.setRadius(4.0f);
        cam.setAzimuth(0.0f);
        cam.setElevation(0.0f);

        auto projectPt = [&](const glm::vec3& pt) -> glm::vec2 {
            const glm::mat4 vp = cam.getProjectionMatrix(1280.0f / 720.0f, 45.0f, 0.05f, 100.0f) *
                                 cam.getViewMatrix();
            const glm::vec4 clip = vp * glm::vec4(pt, 1.0f);
            const glm::vec3 ndc = glm::vec3(clip) / clip.w;
            return glm::vec2((ndc.x * 0.5f + 0.5f) * 1280.0f,
                             (ndc.y * 0.5f + 0.5f) * 720.0f);
        };

        const glm::vec3 frontPt(0.0f, 0.0f, 1.0f);
        const glm::vec2 baseFrontPx = projectPt(frontPt);
        REQUIRE(baseFrontPx.x == Catch::Approx(640.0f).margin(1e-2f));
        REQUIRE(baseFrontPx.y == Catch::Approx(360.0f).margin(1e-2f));

        // 1. Maya Tumble RIGHT (dx > 0): azimuth decreases, camera orbits LEFT, front face rotates RIGHT on screen
        {
            Camera c = cam;
            const float azBefore = c.getAzimuth();
            c.tumble(+100.0f, 0.0f);
            REQUIRE(c.getAzimuth() < azBefore);
            REQUIRE(c.getPosition().x < 0.0f);

            const glm::mat4 vp = c.getProjectionMatrix(1280.0f / 720.0f, 45.0f, 0.05f, 100.0f) * c.getViewMatrix();
            const glm::vec4 clip = vp * glm::vec4(frontPt, 1.0f);
            const float screenX = ((clip.x / clip.w) * 0.5f + 0.5f) * 1280.0f;
            REQUIRE(screenX > baseFrontPx.x + 20.0f);
        }

        // 2. Maya Tumble DOWN (dy > 0): elevation increases, camera rises UP, front face tilts DOWN (higher screen Y)
        {
            Camera c = cam;
            const float elBefore = c.getElevation();
            c.tumble(0.0f, +100.0f);
            REQUIRE(c.getElevation() > elBefore);
            REQUIRE(c.getPosition().y > 0.0f);

            const glm::mat4 vp = c.getProjectionMatrix(1280.0f / 720.0f, 45.0f, 0.05f, 100.0f) * c.getViewMatrix();
            const glm::vec4 clip = vp * glm::vec4(frontPt, 1.0f);
            const float screenY = ((clip.y / clip.w) * 0.5f + 0.5f) * 720.0f;
            REQUIRE(screenY > baseFrontPx.y + 20.0f);
        }

        // 3. Maya Tumble UP (dy < 0): elevation decreases, camera drops DOWN, front face tilts UP (lower screen Y)
        {
            Camera c = cam;
            const float elBefore = c.getElevation();
            c.tumble(0.0f, -100.0f);
            REQUIRE(c.getElevation() < elBefore);
            REQUIRE(c.getPosition().y < 0.0f);

            const glm::mat4 vp = c.getProjectionMatrix(1280.0f / 720.0f, 45.0f, 0.05f, 100.0f) * c.getViewMatrix();
            const glm::vec4 clip = vp * glm::vec4(frontPt, 1.0f);
            const float screenY = ((clip.y / clip.w) * 0.5f + 0.5f) * 720.0f;
            REQUIRE(screenY < baseFrontPx.y - 20.0f);
        }

        // 4. Gimbal-safe elevation clamp strictly in [-89.5 deg, +89.5 deg]
        {
            Camera c = cam;
            const float maxRad = glm::radians(89.5f);
            c.tumble(0.0f, +1.0e6f);
            REQUIRE(c.getElevation() == Catch::Approx(maxRad).margin(1e-5f));
            const glm::mat4 vTop = c.getViewMatrix();
            for (int col = 0; col < 4; ++col) {
                for (int row = 0; row < 4; ++row) {
                    REQUIRE(std::isfinite(vTop[col][row]));
                }
            }

            c.tumble(0.0f, -2.0e6f);
            REQUIRE(c.getElevation() == Catch::Approx(-maxRad).margin(1e-5f));
            const glm::mat4 vBot = c.getViewMatrix();
            for (int col = 0; col < 4; ++col) {
                for (int row = 0; row < 4; ++row) {
                    REQUIRE(std::isfinite(vBot[col][row]));
                }
            }
        }

        // 5. Maya Track / Pan 1:1 exact pixel tracking at target plane
        {
            Camera c = cam;
            c.track(+120.0f, +90.0f, 720.0f, 45.0f);
            REQUIRE(c.getTarget().x < 0.0f); // Camera & target moved LEFT
            REQUIRE(c.getTarget().y > 0.0f); // Camera & target moved UP

            const glm::mat4 vp = c.getProjectionMatrix(1280.0f / 720.0f, 45.0f, 0.05f, 100.0f) * c.getViewMatrix();
            const glm::vec4 clip = vp * glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
            const glm::vec2 shiftedPx(((clip.x / clip.w) * 0.5f + 0.5f) * 1280.0f,
                                      ((clip.y / clip.w) * 0.5f + 0.5f) * 720.0f);
            // World origin at target depth moves EXACTLY (+120 px right, +90 px down)
            REQUIRE(shiftedPx.x == Catch::Approx(640.0f + 120.0f).margin(0.5f));
            REQUIRE(shiftedPx.y == Catch::Approx(360.0f + 90.0f).margin(0.5f));
        }

        // 6. Maya Dolly / Zoom (Alt+RMB drag right/down = IN, left/up = OUT; scroll up = IN, down = OUT)
        {
            Camera c = cam;
            const float r0 = c.getRadius();

            c.dolly(+100.0f, 0.0f);
            REQUIRE(c.getRadius() < r0);
            c.dolly(-100.0f, 0.0f);
            REQUIRE(c.getRadius() == Catch::Approx(r0).margin(1e-4f));

            c.dolly(0.0f, +100.0f);
            REQUIRE(c.getRadius() < r0);
            c.dolly(0.0f, -100.0f);
            REQUIRE(c.getRadius() == Catch::Approx(r0).margin(1e-4f));

            c.zoom(+2.0f * Camera::kDefaultScrollSensitivity);
            REQUIRE(c.getRadius() < r0);
            c.zoom(-2.0f * Camera::kDefaultScrollSensitivity);
            REQUIRE(c.getRadius() == Catch::Approx(r0).margin(1e-4f));
        }
    }

    // --- Part B: Visual GPU Pixel-Render Verification (before/after rendered centroids & areas) ---
    {
        const std::filesystem::path tmpUsda = getScreenshotDir() / "test_maya_camera_probe.usda";
        {
            std::ofstream ofs(tmpUsda);
            // White-centered cube at origin + small bright blue marker cube protruding on front (+Z = +0.75)
            ofs << "#usda 1.0\n"
                   "(\n"
                   "    defaultPrim = \"World\"\n"
                   "    metersPerUnit = 1.0\n"
                   "    upAxis = \"Y\"\n"
                   ")\n"
                   "def Xform \"World\" {\n"
                   "    def Scope \"Looks\" {\n"
                   "        def Material \"Mat_RedBody\" {\n"
                   "            token outputs:surface.connect = </World/Looks/Mat_RedBody/PBR.outputs:surface>\n"
                   "            def Shader \"PBR\" {\n"
                   "                uniform token info:id = \"UsdPreviewSurface\"\n"
                   "                color3f inputs:diffuseColor = (0.95, 0.08, 0.08)\n"
                   "                token outputs:surface\n"
                   "            }\n"
                   "        }\n"
                   "        def Material \"Mat_BlueFront\" {\n"
                   "            token outputs:surface.connect = </World/Looks/Mat_BlueFront/PBR.outputs:surface>\n"
                   "            def Shader \"PBR\" {\n"
                   "                uniform token info:id = \"UsdPreviewSurface\"\n"
                   "                color3f inputs:diffuseColor = (0.05, 0.15, 0.98)\n"
                   "                token outputs:surface\n"
                   "            }\n"
                   "        }\n"
                   "    }\n"
                   "    def Mesh \"CenterCube\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
                   "        rel material:binding = </World/Looks/Mat_RedBody>\n"
                   "        int[] faceVertexCounts = [4,4,4,4,4,4]\n"
                   "        int[] faceVertexIndices = [0,1,2,3, 4,5,6,7, 8,9,10,11, 12,13,14,15, 16,17,18,19, 20,21,22,23]\n"
                   "        point3f[] points = [(-0.5,-0.5,0.5),(0.5,-0.5,0.5),(0.5,0.5,0.5),(-0.5,0.5,0.5), (0.5,-0.5,-0.5),(-0.5,-0.5,-0.5),(-0.5,0.5,-0.5),(0.5,0.5,-0.5), (-0.5,0.5,0.5),(0.5,0.5,0.5),(0.5,0.5,-0.5),(-0.5,0.5,-0.5), (-0.5,-0.5,-0.5),(0.5,-0.5,-0.5),(0.5,-0.5,0.5),(-0.5,-0.5,0.5), (0.5,-0.5,0.5),(0.5,-0.5,-0.5),(0.5,0.5,-0.5),(0.5,0.5,0.5), (-0.5,-0.5,-0.5),(-0.5,-0.5,0.5),(-0.5,0.5,0.5),(-0.5,0.5,-0.5)]\n"
                   "    }\n"
                   "    def Mesh \"FrontMarker\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
                   "        rel material:binding = </World/Looks/Mat_BlueFront>\n"
                   "        int[] faceVertexCounts = [4,4,4,4,4,4]\n"
                   "        int[] faceVertexIndices = [0,1,2,3, 4,5,6,7, 8,9,10,11, 12,13,14,15, 16,17,18,19, 20,21,22,23]\n"
                   "        point3f[] points = [(-0.18,-0.18,0.85),(0.18,-0.18,0.85),(0.18,0.18,0.85),(-0.18,0.18,0.85), (0.18,-0.18,0.55),(-0.18,-0.18,0.55),(-0.18,0.18,0.55),(0.18,0.18,0.55), (-0.18,0.18,0.85),(0.18,0.18,0.85),(0.18,0.18,0.55),(-0.18,0.18,0.55), (-0.18,-0.18,0.55),(0.18,-0.18,0.55),(0.18,-0.18,0.85),(-0.18,-0.18,0.85), (0.18,-0.18,0.85),(0.18,-0.18,0.55),(0.18,0.18,0.55),(0.18,0.18,0.85), (-0.18,-0.18,0.55),(-0.18,-0.18,0.85),(-0.18,0.18,0.85),(-0.18,0.18,0.55)]\n"
                   "    }\n"
                   "}\n";
        }

        HeadlessHarness h;
        REQUIRE(h.init(/*forceDisableRT=*/false, 1280u, 720u));
        Scene scene;
        REQUIRE(scene.load(tmpUsda.string()));
        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::Albedo);
        h.activeFovY = 45.0f;
        h.activeNear = 0.05f;
        h.activeFar  = 100.0f;
        h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);

        auto resetProbeCam = [&]() {
            h.camera.setViewportSize(1280u, 720u);
            h.camera.setUp(glm::vec3(0.0f, 1.0f, 0.0f));
            h.camera.setTarget(glm::vec3(0.0f, 0.0f, 0.0f));
            h.camera.setRadius(5.0f);
            h.camera.setAzimuth(0.0f);
            h.camera.setElevation(0.0f);
            h.renderer.resetTemporalHistory();
        };

        struct BlobMetrics {
            float cx = 0.0f;
            float cy = 0.0f;
            uint32_t pixels = 0;
        };

        auto measureBlobs = [&](BlobMetrics& outBlueFront, BlobMetrics& outAllObject) {
            h.renderFrames(2, 0.0f);
            uint32_t w = 0, hgt = 0;
            std::vector<float> hdr;
            REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdr));
            REQUIRE(w == 1280u);
            REQUIRE(hgt == 720u);

            double bSumX = 0.0, bSumY = 0.0;
            double aSumX = 0.0, aSumY = 0.0;
            uint32_t bCnt = 0, aCnt = 0;

            for (uint32_t y = 0; y < hgt; ++y) {
                for (uint32_t x = 0; x < w; ++x) {
                    const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
                    const float r = hdr[idx + 0];
                    const float b = hdr[idx + 2];
                    if (b > 0.70f && r < 0.25f) {
                        bSumX += x;
                        bSumY += y;
                        ++bCnt;
                    }
                    if (r > 0.50f || b > 0.50f) {
                        aSumX += x;
                        aSumY += y;
                        ++aCnt;
                    }
                }
            }
            outBlueFront.pixels = bCnt;
            outBlueFront.cx = (bCnt > 0) ? static_cast<float>(bSumX / bCnt) : 0.0f;
            outBlueFront.cy = (bCnt > 0) ? static_cast<float>(bSumY / bCnt) : 0.0f;
            outAllObject.pixels = aCnt;
            outAllObject.cx = (aCnt > 0) ? static_cast<float>(aSumX / aCnt) : 0.0f;
            outAllObject.cy = (aCnt > 0) ? static_cast<float>(aSumY / aCnt) : 0.0f;
        };

        // Baseline centered view
        resetProbeCam();
        BlobMetrics blueBase{}, allBase{};
        measureBlobs(blueBase, allBase);
        REQUIRE(blueBase.pixels > 500u);
        REQUIRE(allBase.pixels > 5000u);
        REQUIRE(blueBase.cx == Catch::Approx(640.0f).margin(4.0f));
        REQUIRE(blueBase.cy == Catch::Approx(360.0f).margin(4.0f));

        // Visual Tumble RIGHT (dx = +90): blue front marker must rotate RIGHT (cx increases)
        resetProbeCam();
        h.camera.tumble(+90.0f, 0.0f);
        BlobMetrics blueTumbleR{}, allTumbleR{};
        measureBlobs(blueTumbleR, allTumbleR);
        SPDLOG_INFO("Maya Visual TumbleRight: blueCX {:.1f} -> {:.1f}", blueBase.cx, blueTumbleR.cx);
        CHECK(blueTumbleR.cx > blueBase.cx + 35.0f);

        // Visual Tumble DOWN (dy = +90): blue front marker must tilt DOWN (cy increases)
        resetProbeCam();
        h.camera.tumble(0.0f, +90.0f);
        BlobMetrics blueTumbleD{}, allTumbleD{};
        measureBlobs(blueTumbleD, allTumbleD);
        SPDLOG_INFO("Maya Visual TumbleDown: blueCY {:.1f} -> {:.1f}", blueBase.cy, blueTumbleD.cy);
        CHECK(blueTumbleD.cy > blueBase.cy + 35.0f);

        // Visual Tumble UP (dy = -90): blue front marker must tilt UP (cy decreases)
        resetProbeCam();
        h.camera.tumble(0.0f, -90.0f);
        BlobMetrics blueTumbleU{}, allTumbleU{};
        measureBlobs(blueTumbleU, allTumbleU);
        SPDLOG_INFO("Maya Visual TumbleUp: blueCY {:.1f} -> {:.1f}", blueBase.cy, blueTumbleU.cy);
        CHECK(blueTumbleU.cy < blueBase.cy - 35.0f);

        // Visual Track RIGHT & DOWN (dx = +100, dy = +75): whole object shifts right & down ~1:1
        resetProbeCam();
        h.camera.track(+100.0f, +75.0f, 720.0f, 45.0f);
        BlobMetrics blueTrack{}, allTrack{};
        measureBlobs(blueTrack, allTrack);
        SPDLOG_INFO("Maya Visual Track(+100,+75): obj ({:.1f},{:.1f}) -> ({:.1f},{:.1f})",
                    allBase.cx, allBase.cy, allTrack.cx, allTrack.cy);
        CHECK(allTrack.cx == Catch::Approx(allBase.cx + 100.0f).margin(12.0f));
        CHECK(allTrack.cy == Catch::Approx(allBase.cy + 75.0f).margin(12.0f));

        // Visual Dolly IN (dx = +120): object grows noticeably larger in pixels
        resetProbeCam();
        h.camera.dolly(+120.0f, 0.0f);
        BlobMetrics blueIn{}, allIn{};
        measureBlobs(blueIn, allIn);
        SPDLOG_INFO("Maya Visual DollyIn: pixels {} -> {}", allBase.pixels, allIn.pixels);
        CHECK(allIn.pixels > static_cast<uint32_t>(allBase.pixels * 1.6f));

        // Visual Dolly OUT (dx = -120): object shrinks noticeably smaller in pixels
        resetProbeCam();
        h.camera.dolly(-120.0f, 0.0f);
        BlobMetrics blueOut{}, allOut{};
        measureBlobs(blueOut, allOut);
        SPDLOG_INFO("Maya Visual DollyOut: pixels {} -> {}", allBase.pixels, allOut.pixels);
        CHECK(allOut.pixels < static_cast<uint32_t>(allBase.pixels * 0.65f));

        REQUIRE(h.context.getValidationErrorCount() == 0);

        std::error_code ec;
        std::filesystem::remove(tmpUsda, ec);
    }
}

// ============================================================================
// Test 8: Dynamic Real-Time Multi-Resolution Viewport Resize + 0x0 Minimize/Restore
// ============================================================================

TEST_CASE("Dynamic Viewport Resize: 1280x720 -> 640x360 -> 1600x500 -> 500x800 -> 0x0 -> 1280x720 with ImGui & 0 validation errors",
          "[lumen_gi][resize]") {
    REQUIRE(glfwInit() == GLFW_TRUE);

    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_VISIBLE, GLFW_TRUE);
    glfwWindowHint(GLFW_FOCUSED, GLFW_FALSE);
    glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_FALSE);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);

    GLFWwindow* window = glfwCreateWindow(1280, 720, "DynamicResizeTest", nullptr, nullptr);
    REQUIRE(window != nullptr);

    VulkanContext context;
    Renderer renderer;
    ImGuiContext imguiCtx;
    ImGuiRenderer imguiRenderer;

    struct ResizeTestCleanup {
        VulkanContext& ctx;
        Renderer& ren;
        ImGuiRenderer& igRen;
        ImGuiContext& igCtx;
        GLFWwindow*& win;
        ~ResizeTestCleanup() {
            if (ctx.isInitialized()) {
                ctx.waitIdle();
            }
            ren.setImGuiRenderer(nullptr);
            igRen.shutdown();
            igCtx.shutdown();
            if (ctx.isInitialized()) {
                ren.cleanup(ctx);
                ctx.shutdown();
            }
            if (win) {
                glfwDestroyWindow(win);
                win = nullptr;
            }
            glfwTerminate();
        }
    } cleanupGuard{context, renderer, imguiRenderer, imguiCtx, window};

    REQUIRE(context.initialize(window, /*enableValidationLayers=*/true));

    usd_vk::LumenGISettings settings{};
    settings.renderMode  = usd_vk::RenderMode::LumenGI;
    settings.debugView   = usd_vk::DebugView::Final;
    settings.tonemapMode = usd_vk::TonemapMode::ACES;
    renderer.setGISettings(settings);
    REQUIRE(renderer.initialize(context));

    Camera camera;
    camera.setViewportSize(1280u, 720u);
    renderer.setCamera(&camera);

    Scene scene;
    REQUIRE(scene.load(scenePath("01_cornell_box_gi.usda").string()));
    renderer.setScene(&scene);

    // Position camera cleanly from Cornell Box MainCamera
    {
        const auto& cams = scene.getCameras();
        REQUIRE_FALSE(cams.empty());
        const SceneCamera& cam = cams[0];
        const glm::vec3 center = 0.5f * (scene.getMinBounds() + scene.getMaxBounds());
        const float focusDist = std::clamp(glm::dot(center - cam.position, cam.forward), 0.5f, 100.0f);
        camera.setUp(glm::vec3(0.0f, 1.0f, 0.0f));
        camera.setTarget(cam.position + cam.forward * focusDist);
        camera.setPosition(cam.position);
        renderer.setCameraLens(std::clamp(std::max(cam.fovYDegrees, cam.fovXDegrees), 15.0f, 120.0f),
                               std::max(cam.nearClip, 0.01f),
                               std::max(cam.farClip, 100.0f));
    }

    // Initialize full Dear ImGui context + Vulkan renderer + UI so resize exercises ImGuiRenderer::onSwapchainRecreated
    REQUIRE(imguiCtx.initialize(window, /*enableIniPersistence=*/false));

    const VulkanSwapchain& initialSwapchain = context.getSwapchain();
    REQUIRE(imguiRenderer.initialize(context,
                                     initialSwapchain.getRenderPass(),
                                     std::max(initialSwapchain.getMinImageCount(), 2u),
                                     initialSwapchain.getImageCount(),
                                     0));
    renderer.setImGuiRenderer(&imguiRenderer);

    ImGuiUI imguiUI;
    imguiUI.setRayTracingSupported(context.supportsRayTracing());
    imguiUI.setGISettings(renderer.getGISettings());

    auto renderWithImGui = [&](uint32_t frameCount) {
        for (uint32_t i = 0; i < frameCount; ++i) {
            glfwPollEvents();
            imguiRenderer.newFrame();
            imguiCtx.newFrame();
            imguiUI.render();
            imguiCtx.render();
            renderer.render(context, 0.0f);
        }
        context.waitIdle();
    };

    auto resizeAndVerify = [&](uint32_t reqW, uint32_t reqH) {
        glfwSetWindowSize(window, static_cast<int>(reqW), static_cast<int>(reqH));
        for (int attempt = 0; attempt < 30; ++attempt) {
            glfwPollEvents();
            int fbW = 0, fbH = 0;
            glfwGetFramebufferSize(window, &fbW, &fbH);
            if (fbW == static_cast<int>(reqW) && fbH == static_cast<int>(reqH)) {
                break;
            }
            glfwWaitEventsTimeout(0.01);
        }
        int actualFbW = 0, actualFbH = 0;
        glfwGetFramebufferSize(window, &actualFbW, &actualFbH);
        REQUIRE(actualFbW == static_cast<int>(reqW));
        REQUIRE(actualFbH == static_cast<int>(reqH));

        renderer.notifyFramebufferResized(reqW, reqH);
        renderWithImGui(4u);

        const vk::Extent2D swapExt = context.getSwapchain().getExtent();
        REQUIRE(swapExt.width == reqW);
        REQUIRE(swapExt.height == reqH);
        REQUIRE(camera.getViewportWidth() == reqW);
        REQUIRE(camera.getViewportHeight() == reqH);
        REQUIRE(camera.getAspectRatio() == Catch::Approx(static_cast<float>(reqW) / static_cast<float>(reqH)).margin(1e-4f));

        uint32_t capW = 0, capH = 0;
        std::vector<float> hdr;
        REQUIRE(renderer.captureLinearHDR(context, capW, capH, hdr));
        REQUIRE(capW == reqW);
        REQUIRE(capH == reqH);

        const ImageStats stats = analyzeRect(hdr, capW, capH, 0, 0, capW, capH);
        SPDLOG_INFO("Dynamic Resize {}x{}: meanLum={:.4f}, nonFinite={}, validationErrors={}",
                    capW, capH, stats.meanLuminance, stats.nonFiniteCount, context.getValidationErrorCount());
        REQUIRE(stats.nonFiniteCount == 0u);
        REQUIRE(stats.meanLuminance > 0.02f);
        REQUIRE(context.getValidationErrorCount() == 0u);
    };

    // 1. Initial 1280x720
    renderWithImGui(4u);
    {
        uint32_t w = 0, hgt = 0;
        std::vector<float> hdr;
        REQUIRE(renderer.captureLinearHDR(context, w, hgt, hdr));
        REQUIRE(w == 1280u);
        REQUIRE(hgt == 720u);
        const ImageStats s = analyzeRect(hdr, w, hgt, 0, 0, w, hgt);
        REQUIRE(s.nonFiniteCount == 0u);
        REQUIRE(s.meanLuminance > 0.02f);
        REQUIRE(context.getValidationErrorCount() == 0u);
    }

    // 2. Shrink 1280x720 -> 640x360
    resizeAndVerify(640u, 360u);

    // 3. Ultra-wide 640x360 -> 1600x500
    resizeAndVerify(1600u, 500u);

    // 4. Portrait 1600x500 -> 500x800
    resizeAndVerify(500u, 800u);

    // 5. Minimized 0x0 (must skip rendering cleanly with 0 crashes and 0 validation errors)
    renderer.notifyFramebufferResized(0u, 0u);
    REQUIRE(renderer.isMinimized());
    REQUIRE_FALSE(renderer.handleResize(context));
    for (int i = 0; i < 3; ++i) {
        REQUIRE_NOTHROW(renderer.render(context, 0.0f));
    }
    REQUIRE(context.getValidationErrorCount() == 0u);

    // 6. Restore 0x0 -> 1280x720
    resizeAndVerify(1280u, 720u);
    REQUIRE_FALSE(renderer.isMinimized());
    REQUIRE(context.getValidationErrorCount() == 0u);
}

// ============================================================================
// Test 9: Scene 06 — UsdGeomBasisCurves, UsdGeomPoints & 3D Volumetric Raymarching
// ============================================================================

TEST_CASE("Lumen GI Scene 06: BasisCurves, Points & Volumetric Cloud Plume (ON vs OFF scattering delta)",
          "[lumen_gi][scene06][volumetrics]") {
    HeadlessHarness h;
    REQUIRE(h.init(/*forceDisableRT=*/false));

    Scene scene;
    REQUIRE(scene.load(scenePath("06_curves_points_volumes.usda").string()));
    REQUIRE(scene.getVolumeCount() >= 1u);
    REQUIRE(scene.getMeshCount() >= 3u); // GroundPlane + tessellated FurTuftBundle + LuminousParticles

    h.renderer.setScene(&scene);
    h.renderer.setVolumetricsEnabled(true);
    h.applySceneCamera(scene, 0);
    h.renderFrames(12, 0.0f);

    REQUIRE(h.renderer.getVolumeCount() >= 1u);

    uint32_t w = 0, hgt = 0;
    std::vector<float> hdrVolOn;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrVolOn));
    REQUIRE(w == kTestWidth);
    REQUIRE(hgt == kTestHeight);

    const ImageStats fullOn = analyzeRect(hdrVolOn, w, hgt, 0, 0, w, hgt);
    REQUIRE(fullOn.nonFiniteCount == 0u);
    REQUIRE(fullOn.meanLuminance > 0.02f);

    const glm::mat4 vp = h.currentViewProj(w, hgt);
    const ImageStats curvesROI  = sampleWorldROI(hdrVolOn, w, hgt, vp, glm::vec3(-1.20f, 0.55f, 0.15f), 28);
    const ImageStats pointsROI  = sampleWorldROI(hdrVolOn, w, hgt, vp, glm::vec3(0.00f, 1.15f, 0.20f), 28);
    const ImageStats volumeOnROI = sampleWorldROI(hdrVolOn, w, hgt, vp, glm::vec3(1.25f, 1.15f, -0.15f), 36);
    REQUIRE(curvesROI.nonFiniteCount == 0u);
    REQUIRE(pointsROI.nonFiniteCount == 0u);
    REQUIRE(volumeOnROI.nonFiniteCount == 0u);
    CHECK(curvesROI.meanLuminance > 0.01f);
    CHECK(pointsROI.meanLuminance > 0.01f);
    CHECK(volumeOnROI.meanLuminance > 0.02f);

    // Toggle Volumetrics OFF and assert measurable volumetric scattering delta in CloudPlume ROI
    h.renderer.setVolumetricsEnabled(false);
    h.renderFrames(8, 0.0f);

    std::vector<float> hdrVolOff;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrVolOff));
    const ImageStats fullOff      = analyzeRect(hdrVolOff, w, hgt, 0, 0, w, hgt);
    const ImageStats volumeOffROI = sampleWorldROI(hdrVolOff, w, hgt, vp, glm::vec3(1.25f, 1.15f, -0.15f), 36);
    REQUIRE(fullOff.nonFiniteCount == 0u);

    const float lumDelta = std::abs(volumeOnROI.meanLuminance - volumeOffROI.meanLuminance);
    const float rgbDelta = glm::length(volumeOnROI.mean - volumeOffROI.mean);
    SPDLOG_INFO("Scene06 Volumetrics ON vs OFF CloudPlume ROI: ON=({:.4f},{:.4f},{:.4f} lum={:.4f}) vs OFF=({:.4f},{:.4f},{:.4f} lum={:.4f}) deltaLum={:.4f}",
                volumeOnROI.mean.r, volumeOnROI.mean.g, volumeOnROI.mean.b, volumeOnROI.meanLuminance,
                volumeOffROI.mean.r, volumeOffROI.mean.g, volumeOffROI.mean.b, volumeOffROI.meanLuminance,
                lumDelta);
    CHECK(lumDelta > 0.01f);
    CHECK(rgbDelta > 0.015f);

    REQUIRE(h.context.getValidationErrorCount() == 0u);
}

// ============================================================================
// Test 10: Scene 04 — 113 Instanced Meshes with GPU Frustum Culling ON & OFF
// ============================================================================

TEST_CASE("Lumen GI Scene 04: 113 instanced meshes with GPU Frustum Culling ON vs OFF parity",
          "[lumen_gi][scene04][instancing][culling]") {
    HeadlessHarness h;
    REQUIRE(h.init(/*forceDisableRT=*/false));

    Scene scene;
    REQUIRE(scene.load(scenePath("04_usd_composition_instancing.usda").string()));
    REQUIRE(scene.getInstanceCount() >= 113u);
    REQUIRE(scene.getPrototypeCount() < scene.getInstanceCount());

    h.renderer.setScene(&scene);
    h.applySceneCamera(scene, 0);

    // GPU Frustum Culling ON
    h.renderer.setGpuCullingEnabled(true);
    h.renderFrames(12, 0.0f);

    uint32_t w = 0, hgt = 0;
    std::vector<float> hdrCullOn;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrCullOn));
    const ImageStats statsOn = analyzeRect(hdrCullOn, w, hgt, 0, 0, w, hgt);
    const usd_vk::GpuCullStats cullStats = h.renderer.getGpuCullStats();
    SPDLOG_INFO("Scene04 GPU Culling ON: instances={}, visible={}/{}, meanLum={:.4f}",
                scene.getInstanceCount(), cullStats.visibleInstances, cullStats.totalInstances,
                statsOn.meanLuminance);
    REQUIRE(statsOn.nonFiniteCount == 0u);
    REQUIRE(statsOn.meanLuminance > 0.02f);
    REQUIRE(cullStats.totalInstances >= 113u);
    REQUIRE(cullStats.visibleInstances > 0u);

    // GPU Frustum Culling OFF
    h.renderer.setGpuCullingEnabled(false);
    h.renderer.resetTemporalHistory();
    h.renderFrames(12, 0.0f);

    std::vector<float> hdrCullOff;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrCullOff));
    const ImageStats statsOff = analyzeRect(hdrCullOff, w, hgt, 0, 0, w, hgt);
    REQUIRE(statsOff.nonFiniteCount == 0u);
    REQUIRE(statsOff.meanLuminance > 0.02f);

    // Verify radiometric parity between GPU-culled and unculled renders
    SPDLOG_INFO("Scene04 GPU Culling OFF: meanLum={:.4f} (ON={:.4f})",
                statsOff.meanLuminance, statsOn.meanLuminance);
    CHECK(std::abs(statsOn.meanLuminance - statsOff.meanLuminance) < 0.05f);

    REQUIRE(h.context.getValidationErrorCount() == 0u);
}

// ============================================================================
// Test 11: Scene 03 — Live MaterialX Custom G-Buffer Shaders
// ============================================================================

TEST_CASE("Lumen GI Scene 03: Live MaterialX custom G-Buffer shaders procedural variance",
          "[lumen_gi][scene03][materialx_live]") {
    HeadlessHarness h;
    REQUIRE(h.init(/*forceDisableRT=*/false));

    Scene scene;
    REQUIRE(scene.load(scenePath("03_materialx_nodegraph_showcase.usda").string()));
    h.renderer.setMaterialXLiveShadersEnabled(true);
    h.renderer.setScene(&scene);
    h.applySceneCamera(scene, 0);

    h.renderFrames(16, 0.0f);

    uint32_t w = 0, hgt = 0;
    std::vector<float> hdr;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdr));

    const ImageStats full = analyzeRect(hdr, w, hgt, 0, 0, w, hgt);
    REQUIRE(full.nonFiniteCount == 0u);
    REQUIRE(full.meanLuminance > 0.02f);

    const glm::mat4 vp = h.currentViewProj(w, hgt);
    const float pedestalXs[4] = {-3.0f, -1.0f, 1.0f, 3.0f};
    for (int i = 0; i < 4; ++i) {
        const ImageStats cubeStats   = sampleWorldROI(hdr, w, hgt, vp, glm::vec3(pedestalXs[i] - 0.22f, 0.45f, 0.35f), 20);
        const ImageStats sphereStats = sampleWorldROI(hdr, w, hgt, vp, glm::vec3(pedestalXs[i] + 0.24f, 0.82f, 0.10f), 20);
        const float combinedStd      = cubeStats.lumaStddev + sphereStats.lumaStddev;
        SPDLOG_INFO("Scene03 LiveMtlX Pedestal {}: cubeLum={:.4f} std={:.4f} | sphereLum={:.4f} std={:.4f}",
                    i, cubeStats.meanLuminance, cubeStats.lumaStddev,
                    sphereStats.meanLuminance, sphereStats.lumaStddev);
        CHECK(cubeStats.meanLuminance + sphereStats.meanLuminance > 0.04f);
        CHECK(combinedStd > 0.015f);
    }

    REQUIRE(h.context.getValidationErrorCount() == 0u);
}

// ============================================================================
// Test 12: Full Wave 2 Feature Matrix Smoke (TAAU 0.67x, GPU Skinning+BLAS Refit,
//          Async Compute, MT Recording, captureTonemappedRGBA8 & saveScreenshotEXR)
// ============================================================================

TEST_CASE("Lumen GI Feature Matrix: TAAU 0.67x, GPU Skinning+BLAS Refit, Async Compute, MT Recording, RGBA8 & EXR",
          "[lumen_gi][feature_matrix]") {
    HeadlessHarness h;
    REQUIRE(h.init(/*forceDisableRT=*/false));

    // --- Part A: TAAU 0.67x Upscaling + captureTonemappedRGBA8 + saveScreenshotEXR on Scene 01 ---
    {
        Scene scene;
        REQUIRE(scene.load(scenePath("01_cornell_box_gi.usda").string()));
        h.renderer.setScene(&scene);
        h.applySceneCamera(scene, 0);

        h.renderer.setUpscalerConfig(usd_vk::UpscalerConfig{
            usd_vk::UpscalerBackend::BuiltinTAAU, 0.67f, 0.25f, true
        });
        h.renderFrames(16, 0.0f);

        REQUIRE(h.renderer.isUpscalerActive());
        const vk::Extent2D internalExt = h.renderer.getInternalRenderExtent();
        REQUIRE(internalExt.width < kTestWidth);
        REQUIRE(internalExt.height < kTestHeight);

        uint32_t w = 0, hgt = 0;
        std::vector<float> hdr;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdr));
        REQUIRE(w == kTestWidth);
        REQUIRE(hgt == kTestHeight);
        const ImageStats stats = analyzeRect(hdr, w, hgt, 0, 0, w, hgt);
        REQUIRE(stats.nonFiniteCount == 0u);
        REQUIRE(stats.meanLuminance > 0.04f);

        // Verify captureTonemappedRGBA8 across ACES vs AgX
        std::vector<uint8_t> rgbaAces, rgbaAgx;
        h.renderer.setTonemapMode(usd_vk::TonemapMode::ACES);
        REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, rgbaAces));
        REQUIRE(rgbaAces.size() == static_cast<size_t>(kTestWidth) * kTestHeight * 4u);

        h.renderer.setTonemapMode(usd_vk::TonemapMode::AgX);
        REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, rgbaAgx));
        REQUIRE(rgbaAgx.size() == rgbaAces.size());

        uint64_t diffBytes = 0;
        for (size_t i = 0; i < rgbaAces.size(); ++i) {
            if (rgbaAces[i] != rgbaAgx[i]) ++diffBytes;
        }
        REQUIRE(diffBytes > 50000u);
        h.renderer.setTonemapMode(usd_vk::TonemapMode::ACES);

        // Verify saveScreenshotEXR round-trip into temp_directory_path() & clean up afterward
        const std::filesystem::path exrPath =
            std::filesystem::temp_directory_path() / "usd_vk_lumen_gi_feature_matrix.exr";
        struct ExrCleanup {
            std::filesystem::path p;
            ~ExrCleanup() {
                std::error_code ec;
                std::filesystem::remove(p, ec);
            }
        } exrGuard{exrPath};

        REQUIRE(h.renderer.saveScreenshotEXR(h.context, exrPath));
        REQUIRE(std::filesystem::exists(exrPath));
        REQUIRE(std::filesystem::file_size(exrPath) > 1024u);

        float* exrRgba = nullptr;
        int exrW = 0, exrH = 0;
        const char* exrErr = nullptr;
        const int loadRes = LoadEXR(&exrRgba, &exrW, &exrH, exrPath.string().c_str(), &exrErr);
        if (exrErr) {
            FreeEXRErrorMessage(exrErr);
        }
        REQUIRE(loadRes == TINYEXR_SUCCESS);
        REQUIRE(exrRgba != nullptr);
        REQUIRE(exrW == static_cast<int>(kTestWidth));
        REQUIRE(exrH == static_cast<int>(kTestHeight));

        float maxExrVal = 0.0f;
        uint32_t nonFiniteExr = 0u;
        const size_t totalFloats = static_cast<size_t>(exrW) * static_cast<size_t>(exrH) * 4u;
        for (size_t i = 0; i < totalFloats; i += 4) {
            for (size_t c = 0; c < 3; ++c) {
                const float v = exrRgba[i + c];
                if (!std::isfinite(v)) {
                    ++nonFiniteExr;
                } else {
                    maxExrVal = std::max(maxExrVal, v);
                }
            }
        }
        std::free(exrRgba);
        REQUIRE(nonFiniteExr == 0u);
        REQUIRE(maxExrVal > 1.0f); // HDR linear peaks above 1.0 preserved in EXR

        // Reset upscaler back to native
        h.renderer.setUpscalerConfig(usd_vk::UpscalerConfig{
            usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true
        });
    }

    // --- Part B: Async Compute ON + Multi-Threaded Secondary Recording ON on Scene 04 ---
    {
        Scene scene;
        REQUIRE(scene.load(scenePath("04_usd_composition_instancing.usda").string()));
        h.renderer.setGpuCullingEnabled(true);
        h.renderer.setAsyncComputeEnabled(true);
        h.renderer.setMultithreadedRecording(true);
        h.renderer.setScene(&scene);
        h.applySceneCamera(scene, 0);

        h.renderFrames(10, 0.0f);

        uint32_t w = 0, hgt = 0;
        std::vector<float> hdr;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdr));
        const ImageStats stats = analyzeRect(hdr, w, hgt, 0, 0, w, hgt);
        SPDLOG_INFO("FeatureMatrix AsyncCompute+MTRecording Scene04: meanLum={:.4f}, dedicatedCompute={}, workers={}",
                    stats.meanLuminance, h.renderer.isUsingDedicatedComputeQueue(),
                    h.renderer.getRecorderWorkerCount());
        REQUIRE(stats.nonFiniteCount == 0u);
        REQUIRE(stats.meanLuminance > 0.02f);

        h.renderer.setAsyncComputeEnabled(false);
        h.renderer.setMultithreadedRecording(false);
    }

    // --- Part C: GPU Compute Skinning + In-Place BLAS Refit on walk_cycle.usda ---
    {
        Scene scene;
        const std::filesystem::path walkPath = std::filesystem::path(TEST_DATA_DIR) / "walk_cycle.usda";
        REQUIRE(scene.load(walkPath.string()));
        scene.setGpuSkinningEnabled(true);
        REQUIRE_FALSE(scene.getGpuSkinnedMeshes().empty());

        h.renderer.setGpuSkinningEnabled(true);
        h.renderer.setScene(&scene);
        h.applySceneCamera(scene, 0);

        // In walk_cycle.usda, t=0/12/24 are identical neutral poses while t=6 and t=18 are opposite peak strides
        scene.updateAnimationAtTimeCode(0.0);
        h.renderFrames(6, 0.0f);
        uint32_t w = 0, hgt = 0;
        std::vector<float> hdrT0;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrT0));
        const ImageStats statsT0 = analyzeRect(hdrT0, w, hgt, 0, 0, w, hgt);
        REQUIRE(statsT0.nonFiniteCount == 0u);
        REQUIRE(statsT0.meanLuminance > 0.005f);

        scene.updateAnimationAtTimeCode(6.0);
        h.renderer.resetTemporalHistory();
        h.renderFrames(6, 0.25f);
        std::vector<float> hdrT6;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrT6));
        const ImageStats statsT6 = analyzeRect(hdrT6, w, hgt, 0, 0, w, hgt);
        REQUIRE(statsT6.nonFiniteCount == 0u);
        REQUIRE(statsT6.meanLuminance > 0.005f);

        scene.updateAnimationAtTimeCode(18.0);
        h.renderer.resetTemporalHistory();
        h.renderFrames(6, 0.75f);
        std::vector<float> hdrT18;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrT18));
        const ImageStats statsT18 = analyzeRect(hdrT18, w, hgt, 0, 0, w, hgt);
        REQUIRE(statsT18.nonFiniteCount == 0u);
        REQUIRE(statsT18.meanLuminance > 0.005f);

        // Opposite peak stride poses (t=6 vs t=18) must deform visibly via GPU skinning + BLAS refit
        double absSum = 0.0;
        uint32_t changedPixels = 0u;
        for (size_t i = 0; i + 3 < hdrT6.size(); i += 4) {
            const float d = std::abs(hdrT6[i] - hdrT18[i]) +
                            std::abs(hdrT6[i + 1] - hdrT18[i + 1]) +
                            std::abs(hdrT6[i + 2] - hdrT18[i + 2]);
            absSum += d;
            if (d > 0.05f) {
                ++changedPixels;
            }
        }
        const double meanDiff = absSum / static_cast<double>(hdrT6.size() / 4 * 3);
        SPDLOG_INFO("FeatureMatrix GPU Skinning + BLAS Refit walk_cycle t=6 vs t=18 meanDiff={:.5f}, changedPx={}",
                    meanDiff, changedPixels);
        CHECK(meanDiff > 0.001);
        CHECK(changedPixels > 2000u);
    }

    REQUIRE(h.context.getValidationErrorCount() == 0u);
}

// ============================================================================
// Test 13: True GPU Multi-UDIM Rendering (1001, 1002, 1011, 1111), >256 Bindless
//          Texture Slot Indexing, & Single-VB Unified BDA BLAS Verification
// ============================================================================

TEST_CASE("Lumen GI Scalability: Multi-UDIM GPU lookup (incl. 1111), >256 bindless textures & single-VB BDA",
          "[lumen_gi][udim][bindless][single_vb]") {
    namespace fs = std::filesystem;

    auto writeCustomExrRGB = [](const fs::path& outPath, float r, float g, float b) {
        constexpr int kSize = 16;
        std::vector<float> pR(kSize * kSize, r);
        std::vector<float> pG(kSize * kSize, g);
        std::vector<float> pB(kSize * kSize, b);

        EXRHeader header{};
        InitEXRHeader(&header);
        EXRImage image{};
        InitEXRImage(&image);

        image.num_channels = 3;
        image.width        = kSize;
        image.height       = kSize;
        float* ptrs[3]     = {pB.data(), pG.data(), pR.data()};
        image.images       = reinterpret_cast<unsigned char**>(ptrs);

        header.num_channels = 3;
        header.channels = static_cast<EXRChannelInfo*>(std::calloc(3, sizeof(EXRChannelInfo)));
        header.pixel_types = static_cast<int*>(std::calloc(3, sizeof(int)));
        header.requested_pixel_types = static_cast<int*>(std::calloc(3, sizeof(int)));
        header.compression_type = TINYEXR_COMPRESSIONTYPE_ZIP;

        const char* names[3] = {"rgb.B", "rgb.G", "rgb.R"};
        for (int i = 0; i < 3; ++i) {
            std::snprintf(header.channels[i].name, sizeof(header.channels[i].name), "%s", names[i]);
            header.pixel_types[i]           = TINYEXR_PIXELTYPE_FLOAT;
            header.requested_pixel_types[i] = TINYEXR_PIXELTYPE_HALF;
        }

        const char* err = nullptr;
        const int ret = SaveEXRImageToFile(&image, &header, outPath.string().c_str(), &err);
        if (err) FreeEXRErrorMessage(err);
        std::free(header.channels);
        std::free(header.pixel_types);
        std::free(header.requested_pixel_types);
        REQUIRE(ret == TINYEXR_SUCCESS);
    };

    const fs::path tmpDir = fs::temp_directory_path() / "usd_vk_lumen_udim_256_test";
    std::error_code ec;
    fs::remove_all(tmpDir, ec);
    fs::create_directories(tmpDir, ec);
    struct DirCleanup {
        fs::path p;
        ~DirCleanup() {
            std::error_code e;
            fs::remove_all(p, e);
        }
    } dirGuard{tmpDir};

    // --- Part A: 4-Tile Multi-UDIM (1001=Red, 1002=Green, 1011=Blue, 1111=Yellow) + RT Bounce ---
    {
        writeCustomExrRGB(tmpDir / "udim_albedo.1001.exr", 0.92f, 0.06f, 0.06f);
        writeCustomExrRGB(tmpDir / "udim_albedo.1002.exr", 0.06f, 0.92f, 0.06f);
        writeCustomExrRGB(tmpDir / "udim_albedo.1011.exr", 0.06f, 0.06f, 0.92f);
        writeCustomExrRGB(tmpDir / "udim_albedo.1111.exr", 0.92f, 0.92f, 0.06f);

        const fs::path udimUsda = tmpDir / "multi_udim_scene.usda";
        {
            std::ofstream ofs(udimUsda);
            ofs << "#usda 1.0\n"
                   "(\n"
                   "    defaultPrim = \"World\"\n"
                   "    metersPerUnit = 1.0\n"
                   "    upAxis = \"Y\"\n"
                   ")\n"
                   "def Xform \"World\" {\n"
                   "    def Scope \"Looks\" {\n"
                   "        def Material \"Mat_Udim\" {\n"
                   "            token outputs:surface.connect = </World/Looks/Mat_Udim/PBR.outputs:surface>\n"
                   "            def Shader \"PBR\" {\n"
                   "                uniform token info:id = \"UsdPreviewSurface\"\n"
                   "                color3f inputs:diffuseColor.connect = </World/Looks/Mat_Udim/Tex.outputs:rgb>\n"
                   "                float inputs:roughness = 0.6\n"
                   "                token outputs:surface\n"
                   "            }\n"
                   "            def Shader \"Tex\" {\n"
                   "                uniform token info:id = \"UsdUVTexture\"\n"
                   "                asset inputs:file = @./udim_albedo.<UDIM>.exr@\n"
                   "                float2 inputs:st.connect = </World/Looks/Mat_Udim/ST.outputs:result>\n"
                   "                float3 outputs:rgb\n"
                   "            }\n"
                   "            def Shader \"ST\" {\n"
                   "                uniform token info:id = \"UsdPrimvarReader_float2\"\n"
                   "                token inputs:varname = \"st\"\n"
                   "                float2 outputs:result\n"
                   "            }\n"
                   "        }\n"
                   "    }\n"
                   "    def DistantLight \"Sun\" {\n"
                   "        float inputs:intensity = 3.0\n"
                   "        float3 xformOp:rotateXYZ = (-20, 10, 0)\n"
                   "        uniform token[] xformOpOrder = [\"xformOp:rotateXYZ\"]\n"
                   "    }\n"
                   "    def Mesh \"UdimQuads\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
                   "        rel material:binding = </World/Looks/Mat_Udim>\n"
                   "        int[] faceVertexCounts = [4, 4, 4, 4]\n"
                   "        int[] faceVertexIndices = [0,1,2,3, 4,5,6,7, 8,9,10,11, 12,13,14,15]\n"
                   "        point3f[] points = [\n"
                   "            (-2.0,  0.1, 0), (-0.1,  0.1, 0), (-0.1,  2.0, 0), (-2.0,  2.0, 0),\n"
                   "            ( 0.1,  0.1, 0), ( 2.0,  0.1, 0), ( 2.0,  2.0, 0), ( 0.1,  2.0, 0),\n"
                   "            (-2.0, -2.0, 0), (-0.1, -2.0, 0), (-0.1, -0.1, 0), (-2.0, -0.1, 0),\n"
                   "            ( 0.1, -2.0, 0), ( 2.0, -2.0, 0), ( 2.0, -0.1, 0), ( 0.1, -0.1, 0)\n"
                   "        ]\n"
                   "        texCoord2f[] primvars:st = [\n"
                   "            (0.1, 0.1), (0.9, 0.1), (0.9, 0.9), (0.1, 0.9),\n"
                   "            (1.1, 0.1), (1.9, 0.1), (1.9, 0.9), (1.1, 0.9),\n"
                   "            (0.1, 1.1), (0.9, 1.1), (0.9, 1.9), (0.1, 1.9),\n"
                   "            (0.1, 11.1), (0.9, 11.1), (0.9, 11.9), (0.1, 11.9)\n"
                   "        ] (interpolation = \"vertex\")\n"
                   "    }\n"
                   "}\n";
        }

        HeadlessHarness h;
        REQUIRE(h.init(/*forceDisableRT=*/false, 640u, 480u));

        Scene scene;
        REQUIRE(scene.load(udimUsda.string()));
        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::Albedo);
        h.camera.setUp(glm::vec3(0.0f, 1.0f, 0.0f));
        h.camera.setTarget(glm::vec3(0.0f, 0.0f, 0.0f));
        h.camera.setPosition(glm::vec3(0.0f, 0.0f, 6.0f));
        h.activeFovY = 45.0f;
        h.activeNear = 0.05f;
        h.activeFar  = 100.0f;
        h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);

        h.renderFrames(4, 0.0f);

        const usd_vk::LumenGIStats stats = h.renderer.getGIStats();
        REQUIRE(stats.udimSetCount == 1u);
        REQUIRE(stats.udimTileCount == 4u);
        REQUIRE(stats.geometryVramBytes > 0u);
        REQUIRE(stats.triangleCount == 8u);

        uint32_t w = 0, hgt = 0;
        std::vector<float> hdrAlb;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrAlb));
        const glm::mat4 vp = h.currentViewProj(w, hgt);

        const ImageStats q1001 = sampleWorldROI(hdrAlb, w, hgt, vp, glm::vec3(-1.05f,  1.05f, 0.0f), 10);
        const ImageStats q1002 = sampleWorldROI(hdrAlb, w, hgt, vp, glm::vec3( 1.05f,  1.05f, 0.0f), 10);
        const ImageStats q1011 = sampleWorldROI(hdrAlb, w, hgt, vp, glm::vec3(-1.05f, -1.05f, 0.0f), 10);
        const ImageStats q1111 = sampleWorldROI(hdrAlb, w, hgt, vp, glm::vec3( 1.05f, -1.05f, 0.0f), 10);

        SPDLOG_INFO("Multi-UDIM Albedo: 1001=({:.2f},{:.2f},{:.2f}) 1002=({:.2f},{:.2f},{:.2f}) "
                    "1011=({:.2f},{:.2f},{:.2f}) 1111=({:.2f},{:.2f},{:.2f})",
                    q1001.mean.r, q1001.mean.g, q1001.mean.b,
                    q1002.mean.r, q1002.mean.g, q1002.mean.b,
                    q1011.mean.r, q1011.mean.g, q1011.mean.b,
                    q1111.mean.r, q1111.mean.g, q1111.mean.b);

        CHECK(q1001.mean.r > 0.70f);
        CHECK(q1001.mean.g < 0.15f);
        CHECK(q1002.mean.g > 0.70f);
        CHECK(q1002.mean.r < 0.15f);
        CHECK(q1011.mean.b > 0.70f);
        CHECK(q1011.mean.r < 0.15f);
        CHECK(q1111.mean.r > 0.70f);
        CHECK(q1111.mean.g > 0.70f);
        CHECK(q1111.mean.b < 0.15f);

        // Also run full LumenGI RT pass on the single-VB BDA BLAS + UDIM scene!
        h.renderer.setDebugView(usd_vk::DebugView::Final);
        h.renderFrames(8, 0.0f);
        std::vector<float> hdrGI;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrGI));
        const ImageStats giFull = analyzeRect(hdrGI, w, hgt, 0, 0, w, hgt);
        REQUIRE(giFull.nonFiniteCount == 0u);
        REQUIRE(giFull.meanLuminance > 0.05f);

        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }

    // --- Part B: >256 Bindless Textures Rendered End-to-End (Material #265 Samples Slot > 260) ---
    {
        const fs::path texDir = tmpDir / "many_tex";
        fs::create_directories(texDir, ec);

        constexpr uint32_t kNumMats = 266u;
        const fs::path manyUsda = tmpDir / "many_bindless_266.usda";
        {
            std::ofstream ofs(manyUsda);
            ofs << "#usda 1.0\n(\n    defaultPrim = \"World\"\n    metersPerUnit = 1.0\n    upAxis = \"Y\"\n)\n"
                   "def Xform \"World\" {\n"
                   "    def Scope \"Looks\" {\n";
            for (uint32_t m = 0; m < kNumMats; ++m) {
                const fs::path texFile = texDir / ("t_" + std::to_string(m) + ".exr");
                if (m + 1u == kNumMats) {
                    // Final material (> slot 265!) is bright magenta
                    writeCustomExrRGB(texFile, 0.95f, 0.05f, 0.95f);
                } else {
                    writeCustomExrRGB(texFile, 0.1f, 0.1f, 0.1f);
                }
                ofs << "        def Material \"Mat_" << m << "\" {\n"
                    << "            token outputs:surface.connect = </World/Looks/Mat_" << m << "/PBR.outputs:surface>\n"
                    << "            def Shader \"PBR\" {\n"
                    << "                uniform token info:id = \"UsdPreviewSurface\"\n"
                    << "                color3f inputs:diffuseColor.connect = </World/Looks/Mat_" << m << "/Tex.outputs:rgb>\n"
                    << "                token outputs:surface\n"
                    << "            }\n"
                    << "            def Shader \"Tex\" {\n"
                    << "                uniform token info:id = \"UsdUVTexture\"\n"
                    << "                asset inputs:file = @./many_tex/t_" << m << ".exr@\n"
                    << "                float2 inputs:st.connect = </World/Looks/Mat_" << m << "/ST.outputs:result>\n"
                    << "                float3 outputs:rgb\n"
                    << "            }\n"
                    << "            def Shader \"ST\" {\n"
                    << "                uniform token info:id = \"UsdPrimvarReader_float2\"\n"
                    << "                token inputs:varname = \"st\"\n"
                    << "                float2 outputs:result\n"
                    << "            }\n"
                    << "        }\n";
            }
            ofs << "    }\n";
            // Emit 1 small hidden/distant quad per material 0..264 so all materials stay referenced,
            // and put material 265 (slot > 260!) right in front of the camera!
            for (uint32_t m = 0; m + 1u < kNumMats; ++m) {
                ofs << "    def Mesh \"Q_" << m << "\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
                    << "        rel material:binding = </World/Looks/Mat_" << m << ">\n"
                    << "        int[] faceVertexCounts = [4]\n"
                    << "        int[] faceVertexIndices = [0,1,2,3]\n"
                    << "        point3f[] points = [(20,20,-5),(20.1,20,-5),(20.1,20.1,-5),(20,20.1,-5)]\n"
                    << "        texCoord2f[] primvars:st = [(0,0),(1,0),(1,1),(0,1)] (interpolation = \"vertex\")\n"
                    << "    }\n";
            }
            ofs << "    def Mesh \"HeroHighSlotQuad\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
                << "        rel material:binding = </World/Looks/Mat_" << (kNumMats - 1u) << ">\n"
                << "        int[] faceVertexCounts = [4]\n"
                << "        int[] faceVertexIndices = [0,1,2,3]\n"
                << "        point3f[] points = [(-1.5,-1.5,0),(1.5,-1.5,0),(1.5,1.5,0),(-1.5,1.5,0)]\n"
                << "        texCoord2f[] primvars:st = [(0,0),(1,0),(1,1),(0,1)] (interpolation = \"vertex\")\n"
                << "    }\n"
                << "}\n";
        }

        HeadlessHarness h;
        REQUIRE(h.init(/*forceDisableRT=*/false, 320u, 240u));

        Scene scene;
        REQUIRE(scene.load(manyUsda.string()));
        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::Albedo);
        h.camera.setUp(glm::vec3(0.0f, 1.0f, 0.0f));
        h.camera.setTarget(glm::vec3(0.0f, 0.0f, 0.0f));
        h.camera.setPosition(glm::vec3(0.0f, 0.0f, 4.0f));
        h.activeFovY = 45.0f;
        h.activeNear = 0.05f;
        h.activeFar  = 100.0f;
        h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);

        h.renderFrames(3, 0.0f);

        const usd_vk::LumenGIStats stats = h.renderer.getGIStats();
        SPDLOG_INFO("High-Slot Bindless Test: textures={}, prototypes={}, geoVram={} B",
                    stats.textureCount, stats.prototypeCount, stats.geometryVramBytes);
        REQUIRE(stats.textureCount >= kNumMats + 4u);

        uint32_t w = 0, hgt = 0;
        std::vector<float> hdrAlb;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrAlb));
        const glm::mat4 vp = h.currentViewProj(w, hgt);
        const ImageStats hero = sampleWorldROI(hdrAlb, w, hgt, vp, glm::vec3(0.0f, 0.0f, 0.0f), 12);
        SPDLOG_INFO("High-Slot (>260) Magenta Quad RGB=({:.2f},{:.2f},{:.2f})",
                    hero.mean.r, hero.mean.g, hero.mean.b);
        CHECK(hero.mean.r > 0.75f);
        CHECK(hero.mean.g < 0.15f);
        CHECK(hero.mean.b > 0.75f);

        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}

// ============================================================================
// TEST 14: Wave-2 Look-Dev & Performance Fixes
//   - P0-2 / P0-3: Transparent Dielectric Glass RT Shadow Transmission & G-Buffer Preservation
//   - P0-1 / P1-2 / P2-2: Multi-Light RIS (> 6 lights) + Spatiotemporal Direct Denoising + 2-Sided CylinderLight
//   - P1-3: Fast Dynamic Geocache In-Place VB + BLAS Refit (No Static Rebuild!)
// ============================================================================

TEST_CASE("Lumen GI Wave 2: Transparent Glass RT Shadows, Multi-Light RIS & Dynamic Geocache Refit",
          "[lumen_gi][glass][ris][geocache]")
{
    namespace fs = std::filesystem;
    const fs::path tmpDir = fs::temp_directory_path() / "usd_vk_wave2_tests";
    std::error_code ec;
    fs::create_directories(tmpDir, ec);

    // --- Part A: Dielectric Glass Transmits Sunlight in RT & Renders Through G-Buffer ---
    {
        const fs::path glassUsda = tmpDir / "glass_rt_shadows.usda";
        {
            std::ofstream ofs(glassUsda);
            ofs << R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_Floor" {
            token outputs:surface.connect = </World/Looks/Mat_Floor/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.85, 0.85, 0.85)
                float inputs:roughness = 0.85
                token outputs:surface
            }
        }
        def Material "Mat_Glass" {
            token outputs:surface.connect = </World/Looks/Mat_Glass/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.95, 0.98, 1.0)
                float inputs:roughness = 0.04
                float inputs:metallic = 0.0
                float inputs:ior = 1.5
                float inputs:opacity = 0.05
                float inputs:opacityThreshold = 0.0
                token outputs:surface
            }
        }
        def Material "Mat_OpaqueBlocker" {
            token outputs:surface.connect = </World/Looks/Mat_OpaqueBlocker/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.15, 0.15, 0.15)
                float inputs:roughness = 0.9
                token outputs:surface
            }
        }
    }
    def DistantLight "OverheadSun" {
        color3f inputs:color = (1.0, 0.98, 0.92)
        float inputs:intensity = 5.0
        float inputs:angle = 0.53
        float3 xformOp:rotateXYZ = (-90, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }
    def Mesh "Floor" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Floor>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-5, 0, -5), (5, 0, -5), (5, 0, 5), (-5, 0, 5)]
        normal3f[] normals = [(0, 1, 0), (0, 1, 0), (0, 1, 0), (0, 1, 0)] (interpolation = "vertex")
    }
    def Mesh "GlassRoofLeft" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Glass>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-4.0, 2.0, -4.0), (-0.2, 2.0, -4.0), (-0.2, 2.0, 4.0), (-4.0, 2.0, 4.0)]
        normal3f[] normals = [(0, 1, 0), (0, 1, 0), (0, 1, 0), (0, 1, 0)] (interpolation = "vertex")
    }
    def Mesh "OpaqueRoofRight" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_OpaqueBlocker>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(0.2, 2.0, -4.0), (4.0, 2.0, -4.0), (4.0, 2.0, 4.0), (0.2, 2.0, 4.0)]
        normal3f[] normals = [(0, 1, 0), (0, 1, 0), (0, 1, 0), (0, 1, 0)] (interpolation = "vertex")
    }
}
)";
        }

        HeadlessHarness h;
        REQUIRE(h.init(/*forceDisableRT=*/false, 320u, 240u));

        Scene scene;
        REQUIRE(scene.load(glassUsda.string()));
        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::DirectLighting);
        h.camera.setUp(glm::vec3(0.0f, 1.0f, 0.0f));
        h.camera.setTarget(glm::vec3(0.0f, 0.0f, 0.0f));
        h.camera.setPosition(glm::vec3(0.0f, 1.4f, 4.2f));
        h.activeFovY = 48.0f;
        h.activeNear = 0.05f;
        h.activeFar  = 100.0f;
        h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);

        h.renderFrames(8, 0.0f);

        uint32_t w = 0, hgt = 0;
        std::vector<float> hdrDirect;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrDirect));
        const glm::mat4 vp = h.currentViewProj(w, hgt);
        const ImageStats underGlass  = sampleWorldROI(hdrDirect, w, hgt, vp, glm::vec3(-1.8f, 0.0f, 0.0f), 10);
        const ImageStats underOpaque = sampleWorldROI(hdrDirect, w, hgt, vp, glm::vec3( 1.8f, 0.0f, 0.0f), 10);

        SPDLOG_INFO("Glass RT Shadow Test: underGlass lum={:.3f} vs underOpaque lum={:.4f}",
                    underGlass.meanLuminance, underOpaque.meanLuminance);
        REQUIRE(underGlass.nonFiniteCount == 0u);
        REQUIRE(underOpaque.nonFiniteCount == 0u);
        CHECK(underGlass.meanLuminance > 0.50f);
        CHECK(underOpaque.meanLuminance < 0.05f);
        CHECK(underGlass.meanLuminance > underOpaque.meanLuminance * 8.0f);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }

    // --- Part B: Multi-Light RIS (> 6 lights) + 2-Sided CylinderLight + Direct Denoising ---
    {
        const fs::path risUsda = tmpDir / "multi_light_ris_16.usda";
        {
            std::ofstream ofs(risUsda);
            ofs << R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_Floor" {
            token outputs:surface.connect = </World/Looks/Mat_Floor/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.8, 0.8, 0.8)
                float inputs:roughness = 0.75
                token outputs:surface
            }
        }
    }
    def Mesh "Floor" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Floor>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-5, 0, -5), (5, 0, -5), (5, 0, 5), (-5, 0, 5)]
        normal3f[] normals = [(0, 1, 0), (0, 1, 0), (0, 1, 0), (0, 1, 0)] (interpolation = "vertex")
    }
    def RectLight "MainOverhead" {
        float inputs:intensity = 6.0
        float inputs:width = 2.5
        float inputs:height = 2.5
        color3f inputs:color = (1.0, 0.96, 0.90)
        float3 xformOp:translate = (0, 2.5, 0)
        float3 xformOp:rotateXYZ = (-90, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateXYZ"]
    }
    def CylinderLight "FluorescentTube" {
        float inputs:intensity = 8.0
        float inputs:length = 2.0
        float inputs:radius = 0.1
        color3f inputs:color = (0.85, 0.95, 1.0)
        float3 xformOp:translate = (0, 2.0, -0.5)
        float3 xformOp:rotateXYZ = (90, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateXYZ"]
    }
)";
            // Add 14 additional small sphere LEDs so lightCount = 16 (> 6 RIS threshold!)
            for (int i = 0; i < 14; ++i) {
                const float x = -3.0f + 0.45f * static_cast<float>(i);
                ofs << "    def SphereLight \"Led_" << i << "\" {\n"
                    << "        float inputs:intensity = 0.5\n"
                    << "        float inputs:radius = 0.08\n"
                    << "        color3f inputs:color = (0.4, 0.9, 0.5)\n"
                    << "        float3 xformOp:translate = (" << x << ", 1.8, -1.5)\n"
                    << "        uniform token[] xformOpOrder = [\"xformOp:translate\"]\n"
                    << "    }\n";
            }
            ofs << "}\n";
        }

        HeadlessHarness h;
        REQUIRE(h.init(/*forceDisableRT=*/false, 320u, 240u));

        Scene scene;
        REQUIRE(scene.load(risUsda.string()));
        REQUIRE(scene.getLightCount() == 16u);
        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::DirectLighting);
        h.camera.setUp(glm::vec3(0.0f, 1.0f, 0.0f));
        h.camera.setTarget(glm::vec3(0.0f, 0.0f, 0.0f));
        h.camera.setPosition(glm::vec3(0.0f, 2.2f, 3.8f));
        h.activeFovY = 48.0f;
        h.activeNear = 0.05f;
        h.activeFar  = 100.0f;
        h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);

        h.renderFrames(16, 0.0f);

        uint32_t w = 0, hgt = 0;
        std::vector<float> hdrDirect;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrDirect));
        const glm::mat4 vp = h.currentViewProj(w, hgt);
        const ImageStats centerPatch = sampleWorldROI(hdrDirect, w, hgt, vp, glm::vec3(0.0f, 0.0f, 0.0f), 16);
        SPDLOG_INFO("Multi-Light RIS (16 lights) Direct: meanLum={:.3f} maxR={:.3f} stdDev={:.4f}",
                    centerPatch.meanLuminance, centerPatch.maxVal.r, centerPatch.lumaStddev);
        REQUIRE(centerPatch.nonFiniteCount == 0u);
        CHECK(centerPatch.meanLuminance > 0.20f);
        // Spatiotemporal direct denoiser keeps patch smooth (relative stdDev < 30% of mean!)
        CHECK(centerPatch.lumaStddev < centerPatch.meanLuminance * 0.30f);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }

    // --- Part C: Dynamic Geocache In-Place VB + BLAS Refit (No Full Static Rebuild) ---
    {
        const fs::path geoUsda = tmpDir / "dynamic_geocache_refit.usda";
        {
            std::ofstream ofs(geoUsda);
            ofs << R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
    startTimeCode = 1
    endTimeCode = 5
    timeCodesPerSecond = 24
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_Green" {
            token outputs:surface.connect = </World/Looks/Mat_Green/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.05, 0.92, 0.08)
                float inputs:roughness = 0.6
                token outputs:surface
            }
        }
    }
    def DistantLight "Sun" {
        float inputs:intensity = 3.0
        float3 xformOp:rotateXYZ = (-20, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }
    def Mesh "MovingGeocacheQuad" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Green>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points.timeSamples = {
            1: [(-2.0, -0.8, 0), (-0.4, -0.8, 0), (-0.4, 0.8, 0), (-2.0, 0.8, 0)],
            5: [( 0.4, -0.8, 0), ( 2.0, -0.8, 0), ( 2.0, 0.8, 0), ( 0.4, 0.8, 0)],
        }
        normal3f[] normals (
            interpolation = "vertex"
        )
        normal3f[] normals.timeSamples = {
            1: [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)],
            5: [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)],
        }
    }
}
)";
        }

        HeadlessHarness h;
        REQUIRE(h.init(/*forceDisableRT=*/false, 320u, 240u));

        Scene scene;
        usd_vk::SceneLoadOptions opts{};
        opts.initialTimeCode = 1.0;
        REQUIRE(scene.load(geoUsda.string(), opts));
        REQUIRE(!scene.getDynamicPrototypeIds().empty());

        const uint64_t geomRev0 = scene.getGeometryRevision();
        const uint64_t dynRev0  = scene.getDynamicVertexRevision();

        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::Albedo);
        h.camera.setUp(glm::vec3(0.0f, 1.0f, 0.0f));
        h.camera.setTarget(glm::vec3(0.0f, 0.0f, 0.0f));
        h.camera.setPosition(glm::vec3(0.0f, 0.0f, 5.0f));
        h.activeFovY = 45.0f;
        h.activeNear = 0.05f;
        h.activeFar  = 100.0f;
        h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);

        h.renderFrames(3, 0.0f);

        uint32_t w = 0, hgt = 0;
        std::vector<float> albF1;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, albF1));
        const glm::mat4 vp = h.currentViewProj(w, hgt);
        const ImageStats leftF1  = sampleWorldROI(albF1, w, hgt, vp, glm::vec3(-1.2f, 0.0f, 0.0f), 8);
        const ImageStats rightF1 = sampleWorldROI(albF1, w, hgt, vp, glm::vec3( 1.2f, 0.0f, 0.0f), 8);
        CHECK(leftF1.mean.g > 0.70f);
        CHECK(rightF1.mean.g < 0.05f);

        // Advance to frame 5 -> constant-topology geocache updates ONLY dynamic vertex revision!
        REQUIRE(scene.updateAnimationAtTimeCode(5.0));
        CHECK(scene.getGeometryRevision() == geomRev0);
        CHECK(scene.getDynamicVertexRevision() > dynRev0);

        // Second call at identical timeCode must early-out cleanly (P1-1!)
        CHECK_FALSE(scene.updateAnimationAtTimeCode(5.0));

        h.renderFrames(3, 0.0f);

        std::vector<float> albF5;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, albF5));
        const ImageStats leftF5  = sampleWorldROI(albF5, w, hgt, vp, glm::vec3(-1.2f, 0.0f, 0.0f), 8);
        const ImageStats rightF5 = sampleWorldROI(albF5, w, hgt, vp, glm::vec3( 1.2f, 0.0f, 0.0f), 8);
        SPDLOG_INFO("Dynamic Geocache Refit: F1(L={:.2f},R={:.2f}) -> F5(L={:.2f},R={:.2f})",
                    leftF1.mean.g, rightF1.mean.g, leftF5.mean.g, rightF5.mean.g);
        CHECK(leftF5.mean.g < 0.05f);
        CHECK(rightF5.mean.g > 0.70f);

        // Verify hardware RT trace also reflects refitted BLAS at frame 5!
        h.renderer.setDebugView(usd_vk::DebugView::Final);
        h.renderFrames(4, 0.0f);
        std::vector<float> hdrF5;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrF5));
        const ImageStats rightFinalF5 = sampleWorldROI(hdrF5, w, hgt, vp, glm::vec3(1.2f, 0.0f, 0.0f), 8);
        CHECK(rightFinalF5.mean.g > 0.25f);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }

    // --- Part D: R2-P0-2 Textured Material Ignores Houdini Groom-Debug displayColor ---
    {
        const fs::path vcolTex = tmpDir / "white_fur.exr";
        {
            EXRHeader header{};
            InitEXRHeader(&header);
            EXRImage image{};
            InitEXRImage(&image);
            image.num_channels = 3;
            image.width = 4;
            image.height = 4;
            std::vector<float> pR(16, 0.92f), pG(16, 0.90f), pB(16, 0.85f);
            float* ptrs[3] = {pR.data(), pG.data(), pB.data()};
            image.images = reinterpret_cast<unsigned char**>(ptrs);
            header.num_channels = 3;
            header.channels = static_cast<EXRChannelInfo*>(std::calloc(3, sizeof(EXRChannelInfo)));
            header.pixel_types = static_cast<int*>(std::calloc(3, sizeof(int)));
            header.requested_pixel_types = static_cast<int*>(std::calloc(3, sizeof(int)));
            std::snprintf(header.channels[0].name, sizeof(header.channels[0].name), "R");
            std::snprintf(header.channels[1].name, sizeof(header.channels[1].name), "G");
            std::snprintf(header.channels[2].name, sizeof(header.channels[2].name), "B");
            for (int c = 0; c < 3; ++c) {
                header.pixel_types[c] = TINYEXR_PIXELTYPE_FLOAT;
                header.requested_pixel_types[c] = TINYEXR_PIXELTYPE_HALF;
            }
            const char* err = nullptr;
            REQUIRE(SaveEXRImageToFile(&image, &header, vcolTex.string().c_str(), &err) == TINYEXR_SUCCESS);
            if (err) FreeEXRErrorMessage(err);
            std::free(header.channels);
            std::free(header.pixel_types);
            std::free(header.requested_pixel_types);
        }

        const fs::path vcolUsda = tmpDir / "use_vertex_color_guard.usda";
        {
            std::ofstream ofs(vcolUsda);
            ofs << R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_TexturedFur" {
            token outputs:surface.connect = </World/Looks/Mat_TexturedFur/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor.connect = </World/Looks/Mat_TexturedFur/Tex.outputs:rgb>
                float inputs:roughness = 0.8
                token outputs:surface
            }
            def Shader "Tex" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./white_fur.exr@
                float2 inputs:st.connect = </World/Looks/Mat_TexturedFur/ST.outputs:result>
                float3 outputs:rgb
            }
            def Shader "ST" {
                uniform token info:id = "UsdPrimvarReader_float2"
                token inputs:varname = "st"
                float2 outputs:result
            }
        }
    }
    def Mesh "TexturedQuadWithCyanDebugDisplayColor" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_TexturedFur>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1.5, -1.5, 0), (1.5, -1.5, 0), (1.5, 1.5, 0), (-1.5, 1.5, 0)]
        texCoord2f[] primvars:st = [(0,0), (1,0), (1,1), (0,1)] (interpolation = "vertex")
        color3f[] primvars:displayColor = [(0.05, 0.52, 0.42)] (interpolation = "constant")
    }
}
)";
        }

        HeadlessHarness h;
        REQUIRE(h.init(/*forceDisableRT=*/false, 320u, 240u));

        Scene scene;
        REQUIRE(scene.load(vcolUsda.string()));
        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::Albedo);
        h.camera.setUp(glm::vec3(0.0f, 1.0f, 0.0f));
        h.camera.setTarget(glm::vec3(0.0f, 0.0f, 0.0f));
        h.camera.setPosition(glm::vec3(0.0f, 0.0f, 4.0f));
        h.activeFovY = 45.0f;
        h.activeNear = 0.05f;
        h.activeFar  = 100.0f;
        h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);

        h.renderFrames(3, 0.0f);

        uint32_t w = 0, hgt = 0;
        std::vector<float> alb;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, alb));
        const glm::mat4 vp = h.currentViewProj(w, hgt);
        const ImageStats quad = sampleWorldROI(alb, w, hgt, vp, glm::vec3(0.0f, 0.0f, 0.0f), 12);
        SPDLOG_INFO("Textured Fur displayColor Guard RGB=({:.2f},{:.2f},{:.2f})",
                    quad.mean.r, quad.mean.g, quad.mean.b);
        // Must render warm cream-white from texture (0.92,0.90,0.85), NOT multiplied by cyan (0.05,0.52,0.42)!
        CHECK(quad.mean.r > 0.80f);
        CHECK(quad.mean.g > 0.78f);
        CHECK(quad.mean.b > 0.72f);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}
