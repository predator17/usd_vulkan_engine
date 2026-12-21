#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include "camera/camera.hpp"
#include "render/gi/gi_types.hpp"
#include "render/renderer.hpp"
#include "render/vulkan_context.hpp"
#include "scene/scene.hpp"

#include <GLFW/glfw3.h>
#include <glm/glm.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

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
