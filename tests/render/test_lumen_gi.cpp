#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "camera/camera.hpp"
#include "core/path_utils.hpp"
#include "glfw_test_fixture.hpp"
#include "render/gi/gi_types.hpp"
#include "render/gi/lumen_gi_pipeline.hpp"
#include "render/gi/scene_gpu_bridge.hpp"
#include "render/renderer.hpp"
#include "render/shader.hpp"
#include "render/vulkan_buffer.hpp"
#include "render/vulkan_context.hpp"
#include "render/vulkan_swapchain.hpp"
#include "scene/scene.hpp"
#include "scene/selection.hpp"
#include "ui/imgui_context.hpp"
#include "ui/imgui_renderer.hpp"
#include "ui/imgui_ui.hpp"

#include <GLFW/glfw3.h>
#include <glm/glm.hpp>
#include <spdlog/spdlog.h>
#include <tinyexr.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <numeric>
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

constexpr uint32_t kTestWidth = 1280u;
constexpr uint32_t kTestHeight = 720u;

std::filesystem::path getScreenshotDir() {
    std::filesystem::path dir;
    if (const auto envDir = usd_vk::getEnvVar("USD_VK_TEST_SCREENSHOT_DIR"); envDir.has_value()) {
        dir = *envDir;
    } else {
        std::error_code ec;
        const auto tmp = std::filesystem::temp_directory_path(ec);
        dir = ec ? std::filesystem::path("/tmp/usd_vk_lumen_gi_tests") : (tmp / "usd_vk_lumen_gi_tests");
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

std::filesystem::path scenePath(const char* filename) {
    return std::filesystem::path(TEST_DATA_DIR) / "scenes" / filename;
}

struct ScopedTempDir {
    std::filesystem::path dir;

    explicit ScopedTempDir(const std::string& prefix) {
        static std::atomic<uint64_t> counter{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        std::error_code ec;
        const auto base = std::filesystem::temp_directory_path(ec);
        dir = (ec ? std::filesystem::path("/tmp") : base) /
              (prefix + "_" + std::to_string(stamp) + "_" + std::to_string(++counter));
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

struct HeadlessHarness {
    GLFWwindow* window = nullptr;
    VulkanContext context;
    Renderer renderer;
    Camera camera;
    float activeFovY = 45.0f;
    float activeNear = 0.05f;
    float activeFar = 500.0f;
    bool noDisplay = false;

    bool init(bool forceDisableRT = false, uint32_t width = kTestWidth, uint32_t height = kTestHeight) {
        auto& guard = usd_vk::test::GlfwProcessGuard::instance();
        if (!guard.isAvailable()) {
            noDisplay = true;
            return false;
        }

        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);

        window = glfwCreateWindow(static_cast<int>(width), static_cast<int>(height), "LumenGI_Test", nullptr, nullptr);
        if (!window) {
            noDisplay = true;
            cleanup();
            return false;
        }

        if (!context.initialize(window, /*enableValidationLayers=*/true)) {
            cleanup();
            return false;
        }

        usd_vk::LumenGISettings settings{};
        settings.renderMode = usd_vk::RenderMode::LumenGI;
        settings.debugView = usd_vk::DebugView::Final;
        settings.tonemapMode = usd_vk::TonemapMode::ACES;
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
            activeFar = 500.0f;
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

        camera.setFromPose(cam.position, cam.position + cam.forward * focusDist, cam.up);

        // Always use exact vertical FOV (cam.fovYDegrees), NEVER horizontal fovXDegrees!
        activeFovY = std::clamp((std::isfinite(cam.fovYDegrees) && cam.fovYDegrees > 1e-3f) ? cam.fovYDegrees : 45.0f,
                                10.0f, 150.0f);
        activeNear = std::max(cam.nearClip, 0.01f);
        activeFar = std::max(cam.farClip, 100.0f);
        renderer.setCameraLens(activeFovY, activeNear, activeFar);
        renderer.resetTemporalHistory();
    }

    glm::mat4 currentViewProj(uint32_t width, uint32_t height) const {
        const float aspect = static_cast<float>(width) / static_cast<float>(std::max(1u, height));
        return camera.getProjectionMatrix(aspect, activeFovY, activeNear, activeFar) * camera.getViewMatrix();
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
    }

    ~HeadlessHarness() { cleanup(); }
};

#define INIT_HARNESS_OR_SKIP(harness, ...)                                                                             \
    do {                                                                                                               \
        if (!(harness).init(__VA_ARGS__)) {                                                                            \
            if ((harness).noDisplay) {                                                                                 \
                SKIP("No display / GLFW Vulkan support available");                                                    \
            }                                                                                                          \
            FAIL("HeadlessHarness initialization failed");                                                             \
        }                                                                                                              \
    } while (0)

struct ImageStats {
    glm::vec3 mean{0.0f};
    glm::vec3 stddev{0.0f};
    glm::vec3 maxVal{0.0f};
    float meanLuminance = 0.0f;
    float lumaStddev = 0.0f;
    uint32_t sampleCount = 0;
    uint32_t nonFiniteCount = 0;
};

float luminance(const glm::vec3& c) {
    return 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b;
}

ImageStats analyzeRect(const std::vector<float>& rgba, uint32_t width, uint32_t height, uint32_t x0, uint32_t y0,
                       uint32_t x1, uint32_t y1) {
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
        const glm::dvec3 varD = glm::max(sumSq * invN - meanD * meanD, glm::dvec3(0.0));
        s.mean = glm::vec3(meanD);
        s.stddev = glm::vec3(std::sqrt(varD.x), std::sqrt(varD.y), std::sqrt(varD.z));

        const double meanL = lumaSum * invN;
        const double varL = std::max(lumaSumSq * invN - meanL * meanL, 0.0);
        s.meanLuminance = static_cast<float>(meanL);
        s.lumaStddev = static_cast<float>(std::sqrt(varL));
    }
    return s;
}

struct HdrParityStats {
    double rgbMae = 0.0;
    double relRgbMae = 0.0;
    double lumMae = 0.0;
    double meanLumDelta = 0.0;
    double worstTileMeanLumDelta = 0.0;
    double worstTileMeanRgbDelta = 0.0;
    double worstTileRgbMae = 0.0;
    double worstTileRelRgbMae = 0.0;
    uint32_t worstTileX = 0u;
    uint32_t worstTileY = 0u;
    uint32_t tileCount = 0u;
    uint32_t validPixelCount = 0u;
    uint32_t nonFiniteCount = 0u;
};

HdrParityStats compareHdrSpatialParity(const std::vector<float>& rgbaA, const std::vector<float>& rgbaB, uint32_t width,
                                       uint32_t height, uint32_t tileCols = 16u, uint32_t tileRows = 9u) {
    HdrParityStats p{};
    const size_t expectedSize = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    REQUIRE(width > 0u);
    REQUIRE(height > 0u);
    REQUIRE(rgbaA.size() == expectedSize);
    REQUIRE(rgbaB.size() == expectedSize);

    const uint32_t cols = std::max(1u, std::min(tileCols, width));
    const uint32_t rows = std::max(1u, std::min(tileRows, height));

    double totalRgbAbsSum = 0.0;
    double totalRelRgbSum = 0.0;
    double totalLumAbsSum = 0.0;
    double totalLumASum = 0.0;
    double totalLumBSum = 0.0;

    for (uint32_t ty = 0u; ty < rows; ++ty) {
        const uint32_t y0 = (ty * height) / rows;
        const uint32_t y1 = ((ty + 1u) * height) / rows;
        for (uint32_t tx = 0u; tx < cols; ++tx) {
            const uint32_t x0 = (tx * width) / cols;
            const uint32_t x1 = ((tx + 1u) * width) / cols;
            if (x1 <= x0 || y1 <= y0) {
                continue;
            }
            ++p.tileCount;

            glm::dvec3 tileRgbASum(0.0);
            glm::dvec3 tileRgbBSum(0.0);
            double tileLumASum = 0.0;
            double tileLumBSum = 0.0;
            double tileRgbAbsSum = 0.0;
            double tileRelRgbSum = 0.0;
            uint32_t tileValid = 0u;

            for (uint32_t y = y0; y < y1; ++y) {
                for (uint32_t x = x0; x < x1; ++x) {
                    const size_t idx = (static_cast<size_t>(y) * width + x) * 4u;
                    const float rA = rgbaA[idx + 0u];
                    const float gA = rgbaA[idx + 1u];
                    const float bA = rgbaA[idx + 2u];
                    const float rB = rgbaB[idx + 0u];
                    const float gB = rgbaB[idx + 1u];
                    const float bB = rgbaB[idx + 2u];

                    if (!std::isfinite(rA) || !std::isfinite(gA) || !std::isfinite(bA) || !std::isfinite(rB) ||
                        !std::isfinite(gB) || !std::isfinite(bB)) {
                        ++p.nonFiniteCount;
                        continue;
                    }

                    const double dr = std::abs(static_cast<double>(rA) - static_cast<double>(rB));
                    const double dg = std::abs(static_cast<double>(gA) - static_cast<double>(gB));
                    const double db = std::abs(static_cast<double>(bA) - static_cast<double>(bB));
                    const double pxRgbAbs = (dr + dg + db) / 3.0;

                    const double relR =
                        dr / (0.05 + std::max(std::abs(static_cast<double>(rA)), std::abs(static_cast<double>(rB))));
                    const double relG =
                        dg / (0.05 + std::max(std::abs(static_cast<double>(gA)), std::abs(static_cast<double>(gB))));
                    const double relB =
                        db / (0.05 + std::max(std::abs(static_cast<double>(bA)), std::abs(static_cast<double>(bB))));
                    const double pxRelRgb = (relR + relG + relB) / 3.0;

                    const double lumA = static_cast<double>(luminance(glm::vec3(rA, gA, bA)));
                    const double lumB = static_cast<double>(luminance(glm::vec3(rB, gB, bB)));
                    const double pxLumAbs = std::abs(lumA - lumB);

                    tileRgbASum += glm::dvec3(rA, gA, bA);
                    tileRgbBSum += glm::dvec3(rB, gB, bB);
                    tileLumASum += lumA;
                    tileLumBSum += lumB;
                    tileRgbAbsSum += pxRgbAbs;
                    tileRelRgbSum += pxRelRgb;
                    ++tileValid;

                    totalRgbAbsSum += pxRgbAbs;
                    totalRelRgbSum += pxRelRgb;
                    totalLumAbsSum += pxLumAbs;
                    totalLumASum += lumA;
                    totalLumBSum += lumB;
                    ++p.validPixelCount;
                }
            }

            if (tileValid > 0u) {
                const double invTile = 1.0 / static_cast<double>(tileValid);
                const glm::dvec3 meanRgbA = tileRgbASum * invTile;
                const glm::dvec3 meanRgbB = tileRgbBSum * invTile;
                const double tileMeanRgbDelta = (std::abs(meanRgbA.x - meanRgbB.x) + std::abs(meanRgbA.y - meanRgbB.y) +
                                                 std::abs(meanRgbA.z - meanRgbB.z)) /
                                                3.0;
                const double tileMeanLumDelta = std::abs(tileLumASum - tileLumBSum) * invTile;
                const double tileRgbMae = tileRgbAbsSum * invTile;
                const double tileRelRgbMae = tileRelRgbSum * invTile;

                if (tileMeanRgbDelta > p.worstTileMeanRgbDelta) {
                    p.worstTileMeanRgbDelta = tileMeanRgbDelta;
                    p.worstTileX = tx;
                    p.worstTileY = ty;
                }
                p.worstTileMeanLumDelta = std::max(p.worstTileMeanLumDelta, tileMeanLumDelta);
                p.worstTileRgbMae = std::max(p.worstTileRgbMae, tileRgbMae);
                p.worstTileRelRgbMae = std::max(p.worstTileRelRgbMae, tileRelRgbMae);
            }
        }
    }

    if (p.validPixelCount > 0u) {
        const double invN = 1.0 / static_cast<double>(p.validPixelCount);
        p.rgbMae = totalRgbAbsSum * invN;
        p.relRgbMae = totalRelRgbSum * invN;
        p.lumMae = totalLumAbsSum * invN;
        p.meanLumDelta = std::abs(totalLumASum - totalLumBSum) * invN;
    }
    return p;
}

bool projectWorldToPixel(const glm::mat4& viewProj, const glm::vec3& worldPos, uint32_t width, uint32_t height,
                         int& outX, int& outY) {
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

ImageStats sampleWorldROI(const std::vector<float>& rgba, uint32_t width, uint32_t height, const glm::mat4& viewProj,
                          const glm::vec3& worldPos, int halfRadiusPx = 14) {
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
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false);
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
    const ImageStats nearRedCeil = sampleWorldROI(hdrGI, w, hgt, vp, glm::vec3(-0.78f, 1.99f, -0.20f), 16);
    SPDLOG_INFO("Scene01 NearRedFloor RGB=({:.4f},{:.4f},{:.4f}) NearRedCeil RGB=({:.4f},{:.4f},{:.4f})",
                nearRedFloor.mean.r, nearRedFloor.mean.g, nearRedFloor.mean.b, nearRedCeil.mean.r, nearRedCeil.mean.g,
                nearRedCeil.mean.b);
    CHECK(nearRedFloor.mean.r > nearRedFloor.mean.b * 1.15f);
    CHECK(nearRedCeil.mean.r > nearRedCeil.mean.g * 1.15f);
    CHECK(nearRedCeil.mean.r > nearRedCeil.mean.b);

    // 2. Green indirect wall bleed onto white floor / ceiling near right green wall (x = +1.0)
    const ImageStats nearGreenFloor = sampleWorldROI(hdrGI, w, hgt, vp, glm::vec3(0.82f, 0.01f, -0.30f), 16);
    const ImageStats nearGreenCeil = sampleWorldROI(hdrGI, w, hgt, vp, glm::vec3(0.78f, 1.99f, 0.25f), 16);
    SPDLOG_INFO("Scene01 NearGreenFloor RGB=({:.4f},{:.4f},{:.4f}) NearGreenCeil RGB=({:.4f},{:.4f},{:.4f})",
                nearGreenFloor.mean.r, nearGreenFloor.mean.g, nearGreenFloor.mean.b, nearGreenCeil.mean.r,
                nearGreenCeil.mean.g, nearGreenCeil.mean.b);
    CHECK(nearGreenFloor.mean.g > nearGreenFloor.mean.r * 1.08f);
    CHECK(nearGreenCeil.mean.g > nearGreenCeil.mean.r * 1.12f);

    // 3. Blue emissive side strip bounce onto nearby back wall (panel at (0.96, 1.35, -0.55))
    const ImageStats nearBlueBack = sampleWorldROI(hdrGI, w, hgt, vp, glm::vec3(0.75f, 1.35f, -0.99f), 14);
    SPDLOG_INFO("Scene01 NearBlueEmissiveBack RGB=({:.4f},{:.4f},{:.4f})", nearBlueBack.mean.r, nearBlueBack.mean.g,
                nearBlueBack.mean.b);
    CHECK(nearBlueBack.mean.b > nearBlueBack.mean.r * 1.08f);

    // 4. Chrome sphere vs Diffuse sphere specular reflection contrast
    // Left flank of mirror chrome sphere reflects the bright red wall, while its center pole
    // reflects the dark open front of the Cornell box; diffuse sphere shows smooth Lambertian GI.
    const ImageStats chromeRedFlank = sampleWorldROI(hdrGI, w, hgt, vp, glm::vec3(-0.62f, 0.34f, 0.45f), 10);
    const ImageStats chromeCenter = sampleWorldROI(hdrGI, w, hgt, vp, glm::vec3(-0.42f, 0.26f, 0.45f), 10);
    const ImageStats diffuseROI = sampleWorldROI(hdrGI, w, hgt, vp, glm::vec3(0.35f, 0.98f, 0.25f), 22);
    SPDLOG_INFO("Scene01 ChromeFlank RGB=({:.4f},{:.4f},{:.4f}) ChromeCenter Lum={:.4f} | Diffuse "
                "mean=({:.4f},{:.4f},{:.4f}) Lum={:.4f}",
                chromeRedFlank.mean.r, chromeRedFlank.mean.g, chromeRedFlank.mean.b, chromeCenter.meanLuminance,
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
    const ImageStats ceilGI = sampleWorldROI(hdrGI, w, hgt, vp, glm::vec3(-0.65f, 1.99f, -0.45f), 16);
    SPDLOG_INFO("Scene01 CeilingBounce: GI Lum={:.4f} vs DirectOnly Lum={:.4f}", ceilGI.meanLuminance,
                ceilDirect.meanLuminance);
    CHECK(ceilGI.meanLuminance > ceilDirect.meanLuminance + 0.05f);

    REQUIRE(h.context.getValidationErrorCount() == 0);
}

// ============================================================================
// Test 2: Scene 02 — OpenPBR v1.1.2 8x6 Calibration Matrix
// ============================================================================

TEST_CASE("Lumen GI Scene 02: OpenPBR 8x6 lobe calibration & HDR emission", "[lumen_gi][scene02]") {
    HeadlessHarness h;
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false);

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
            const glm::vec3 pos(-3.0f + 1.2f * static_cast<float>(c), 1.2f * static_cast<float>(r), 0.30f);
            grid[r][c] = sampleWorldROI(hdr, w, hgt, vp, pos, 10);
            REQUIRE(grid[r][c].nonFiniteCount == 0);
            REQUIRE(grid[r][c].sampleCount > 0);
        }
        SPDLOG_INFO("Scene02 Row {}: C0_Lum={:.4f} C2_Lum={:.4f} C5_Lum={:.4f} C5_Max={:.4f}", r,
                    grid[r][0].meanLuminance, grid[r][2].meanLuminance, grid[r][5].meanLuminance,
                    std::max({grid[r][5].maxVal.r, grid[r][5].maxVal.g, grid[r][5].maxVal.b}));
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
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false);

    Scene scene;
    REQUIRE(scene.load(scenePath("03_materialx_nodegraph_showcase.usda").string()));
    h.renderer.setScene(&scene);
    h.applySceneCamera(scene, 0);

    h.renderFrames(24, 0.0f);

    const usd_vk::LumenGIStats stats = h.renderer.getGIStats();
    SPDLOG_INFO("Scene03 Stats: materials={}, proceduralMtlX={}, textures={}, blas={}", stats.materialCount,
                stats.proceduralMaterialCount, stats.textureCount, stats.blasCount);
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
        const ImageStats cubeStats = sampleWorldROI(hdr, w, hgt, vp, cubePos, 20);
        const ImageStats sphereStats = sampleWorldROI(hdr, w, hgt, vp, spherePos, 20);
        const float combinedStd = cubeStats.lumaStddev + sphereStats.lumaStddev;
        SPDLOG_INFO("Scene03 Pedestal {}: cubeMeanL={:.4f} std={:.4f} | sphereMeanL={:.4f} std={:.4f}", i,
                    cubeStats.meanLuminance, cubeStats.lumaStddev, sphereStats.meanLuminance, sphereStats.lumaStddev);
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
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false);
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
                alcoveT0Full.meanLuminance, alcoveSphereT0.mean.r, alcoveSphereT0.mean.g, alcoveSphereT0.mean.b,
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
    SPDLOG_INFO("Scene05 SealedChamber (0.10m thin-wall vs 8000-nit panel): meanRGB=({:.6f},{:.6f},{:.6f}) "
                "meanLum={:.6f} max=({:.5f},{:.5f},{:.5f})",
                sealedStats.mean.r, sealedStats.mean.g, sealedStats.mean.b, sealedStats.meanLuminance,
                sealedStats.maxVal.r, sealedStats.maxVal.g, sealedStats.maxVal.b);
    CHECK(sealedStats.meanLuminance < 0.005f);

    // --- Part C: Dynamic GI Animation (t = 60 frames = 2.5s, Cyan MovingBeacon enters alcove!) ---
    h.applySceneCamera(scene, 0);
    scene.updateAnimationAtTimeCode(60.0);
    h.renderFrames(32, 2.5f);

    std::vector<float> hdrAlcoveT60;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrAlcoveT60));
    const ImageStats alcoveT60Full = analyzeRect(hdrAlcoveT60, w, hgt, 0, 0, w, hgt);
    const ImageStats alcoveSphereT60 = sampleWorldROI(hdrAlcoveT60, w, hgt, vpAlcove, glm::vec3(9.2f, 1.0f, 1.5f), 28);
    REQUIRE(alcoveT60Full.nonFiniteCount == 0);
    SPDLOG_INFO("Scene05 Alcove t=60f (MovingBeacon): fullLum={:.4f}, sphereRGB=({:.4f},{:.4f},{:.4f}) lum={:.4f}",
                alcoveT60Full.meanLuminance, alcoveSphereT60.mean.r, alcoveSphereT60.mean.g, alcoveSphereT60.mean.b,
                alcoveSphereT60.meanLuminance);

    // Moving 5000-nit cyan beacon at (8.5, 1.6, 0.9) produces dramatic radiance & cyan shift
    CHECK(alcoveT60Full.meanLuminance > alcoveT0Full.meanLuminance * 1.5f);
    CHECK(alcoveSphereT60.mean.b > alcoveSphereT0.mean.b + 0.05f);

    REQUIRE(h.context.getValidationErrorCount() == 0);
}

// ============================================================================
// Test 5: Non-RT Fallback Mode (--no-rt / forceDisableRT = true)
// ============================================================================

TEST_CASE("Lumen GI Non-RT Fallback: Clean SSGI + analytical OpenPBR with zero validation errors",
          "[lumen_gi][fallback]") {
    HeadlessHarness h;
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/true);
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
    SPDLOG_INFO("Non-RT Fallback Scene01: meanRGB=({:.4f},{:.4f},{:.4f}) meanLum={:.4f} nonFinite={}", full.mean.r,
                full.mean.g, full.mean.b, full.meanLuminance, full.nonFiniteCount);
    REQUIRE(full.nonFiniteCount == 0);
    REQUIRE(full.meanLuminance > 0.03f);
    REQUIRE(h.context.getValidationErrorCount() == 0);
}

// ============================================================================
// Test 6: Outward Front Normals, Negative-Scale Winding, UsdSkel Normals & USDZ Textures
// ============================================================================

TEST_CASE("Lumen GI Regression: Outward front normals, mirrored transforms, UsdSkel normals & USDZ textures",
          "[lumen_gi][normals][regression]") {
    HeadlessHarness h;
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false);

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
        const glm::vec3 nFront =
            decodeN(sampleWorldROI(hdrNormals, w, hgt, vp, glm::vec3(0.35f, 0.86f, 0.51f), 4).mean);
        const glm::vec3 nTop = decodeN(sampleWorldROI(hdrNormals, w, hgt, vp, glm::vec3(0.35f, 1.09f, 0.35f), 4).mean);
        const glm::vec3 nRight =
            decodeN(sampleWorldROI(hdrNormals, w, hgt, vp, glm::vec3(0.58f, 0.86f, 0.35f), 4).mean);
        const glm::vec3 nLeft = decodeN(sampleWorldROI(hdrNormals, w, hgt, vp, glm::vec3(0.12f, 0.86f, 0.35f), 4).mean);
        const glm::vec3 nBot = decodeN(sampleWorldROI(hdrNormals, w, hgt, vp, glm::vec3(0.35f, 0.63f, 0.35f), 4).mean);

        SPDLOG_INFO("Normals Regression Sphere: front=({:.2f},{:.2f},{:.2f}) top=({:.2f},{:.2f},{:.2f}) "
                    "right=({:.2f},{:.2f},{:.2f}) left=({:.2f},{:.2f},{:.2f})",
                    nFront.x, nFront.y, nFront.z, nTop.x, nTop.y, nTop.z, nRight.x, nRight.y, nRight.z, nLeft.x,
                    nLeft.y, nLeft.z);

        CHECK(nFront.z > 0.85f);
        CHECK(nTop.y > 0.55f);
        CHECK(nRight.x > 0.55f);
        CHECK(nLeft.x < -0.55f);
        CHECK(nBot.y < -0.55f);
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
                   "        int[] faceVertexIndices = [0,1,2,3, 4,5,6,7, 8,9,10,11, 12,13,14,15, 16,17,18,19, "
                   "20,21,22,23]\n"
                   "        point3f[] points = [(-1,-1,1),(1,-1,1),(1,1,1),(-1,1,1), "
                   "(1,-1,-1),(-1,-1,-1),(-1,1,-1),(1,1,-1), (-1,1,1),(1,1,1),(1,1,-1),(-1,1,-1), "
                   "(-1,-1,-1),(1,-1,-1),(1,-1,1),(-1,-1,1), (1,-1,1),(1,-1,-1),(1,1,-1),(1,1,1), "
                   "(-1,-1,-1),(-1,-1,1),(-1,1,1),(-1,1,-1)]\n"
                   "        normal3f[] normals = [(0,0,1),(0,0,1),(0,0,1),(0,0,1), "
                   "(0,0,-1),(0,0,-1),(0,0,-1),(0,0,-1), (0,1,0),(0,1,0),(0,1,0),(0,1,0), "
                   "(0,-1,0),(0,-1,0),(0,-1,0),(0,-1,0), (1,0,0),(1,0,0),(1,0,0),(1,0,0), "
                   "(-1,0,0),(-1,0,0),(-1,0,0),(-1,0,0)] (interpolation = \"vertex\")\n"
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
        h.activeFar = 100.0f;
        h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);
        h.renderFrames(4, 0.0f);

        uint32_t w = 0, hgt = 0;
        std::vector<float> hdrNormals;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrNormals));
        const glm::mat4 vp = h.currentViewProj(w, hgt);
        const glm::vec3 nFront =
            sampleWorldROI(hdrNormals, w, hgt, vp, glm::vec3(0.0f, 0.0f, 1.0f), 10).mean * 2.0f - glm::vec3(1.0f);
        SPDLOG_INFO("Normals Regression MirroredBox front=({:.3f},{:.3f},{:.3f})", nFront.x, nFront.y, nFront.z);
        CHECK(nFront.z > 0.95f);

        std::error_code ec;
        std::filesystem::remove(tmpUsda, ec);
    }

    REQUIRE(h.context.getValidationErrorCount() == 0);
}

TEST_CASE("Lumen GI Regression: External USDZ BrainStem normals & CesiumMan embedded textures",
          "[lumen_gi][normals][usdz][external]") {
    const std::filesystem::path brainstemPath =
        std::filesystem::path(TEST_DATA_DIR) / "external/usd-wg-assets/test_assets/USDZ/BrainStem/BrainStem.usdz";
    const std::filesystem::path cesiumPath =
        std::filesystem::path(TEST_DATA_DIR) / "external/usd-wg-assets/test_assets/USDZ/CesiumMan/CesiumMan.usdz";
    if (!std::filesystem::exists(brainstemPath) && !std::filesystem::exists(cesiumPath)) {
        SKIP("Optional external usd-wg-assets USDZ fixtures not installed under data/external/usd-wg-assets");
    }

    HeadlessHarness h;
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false);

    if (std::filesystem::exists(brainstemPath)) {
        Scene scene;
        REQUIRE(scene.load(brainstemPath.string()));
        size_t alignedTris = 0;
        size_t totalTris = 0;
        for (const auto& mesh : scene.getMeshes()) {
            const auto& v = mesh.getVertices();
            const auto& n = mesh.getNormals();
            const auto& idx = mesh.getIndices();
            for (size_t t = 0; t + 2 < idx.size(); t += 3) {
                const uint32_t i0 = idx[t], i1 = idx[t + 1], i2 = idx[t + 2];
                if (i0 >= v.size() || i1 >= v.size() || i2 >= v.size())
                    continue;
                const glm::vec3 faceN = glm::cross(v[i1] - v[i0], v[i2] - v[i0]);
                if (glm::dot(faceN, faceN) < 1e-12f)
                    continue;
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
        uint32_t chromaticPixels = 0;
        uint32_t brightPixels = 0;
        for (size_t i = 0; i + 3 < hdrAlbedo.size(); i += 4) {
            const float r = hdrAlbedo[i + 0];
            const float g = hdrAlbedo[i + 1];
            const float b = hdrAlbedo[i + 2];
            const float maxC = std::max({r, g, b});
            const float minC = std::min({r, g, b});
            if (maxC > 0.5f)
                ++brightPixels;
            if (maxC - minC > 0.15f)
                ++chromaticPixels;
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
            const glm::mat4 vp = cam.getProjectionMatrix(1280.0f / 720.0f, 45.0f, 0.05f, 100.0f) * cam.getViewMatrix();
            const glm::vec4 clip = vp * glm::vec4(pt, 1.0f);
            const glm::vec3 ndc = glm::vec3(clip) / clip.w;
            return glm::vec2((ndc.x * 0.5f + 0.5f) * 1280.0f, (ndc.y * 0.5f + 0.5f) * 720.0f);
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
                   "        int[] faceVertexIndices = [0,1,2,3, 4,5,6,7, 8,9,10,11, 12,13,14,15, 16,17,18,19, "
                   "20,21,22,23]\n"
                   "        point3f[] points = [(-0.5,-0.5,0.5),(0.5,-0.5,0.5),(0.5,0.5,0.5),(-0.5,0.5,0.5), "
                   "(0.5,-0.5,-0.5),(-0.5,-0.5,-0.5),(-0.5,0.5,-0.5),(0.5,0.5,-0.5), "
                   "(-0.5,0.5,0.5),(0.5,0.5,0.5),(0.5,0.5,-0.5),(-0.5,0.5,-0.5), "
                   "(-0.5,-0.5,-0.5),(0.5,-0.5,-0.5),(0.5,-0.5,0.5),(-0.5,-0.5,0.5), "
                   "(0.5,-0.5,0.5),(0.5,-0.5,-0.5),(0.5,0.5,-0.5),(0.5,0.5,0.5), "
                   "(-0.5,-0.5,-0.5),(-0.5,-0.5,0.5),(-0.5,0.5,0.5),(-0.5,0.5,-0.5)]\n"
                   "    }\n"
                   "    def Mesh \"FrontMarker\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
                   "        rel material:binding = </World/Looks/Mat_BlueFront>\n"
                   "        int[] faceVertexCounts = [4,4,4,4,4,4]\n"
                   "        int[] faceVertexIndices = [0,1,2,3, 4,5,6,7, 8,9,10,11, 12,13,14,15, 16,17,18,19, "
                   "20,21,22,23]\n"
                   "        point3f[] points = "
                   "[(-0.18,-0.18,0.85),(0.18,-0.18,0.85),(0.18,0.18,0.85),(-0.18,0.18,0.85), "
                   "(0.18,-0.18,0.55),(-0.18,-0.18,0.55),(-0.18,0.18,0.55),(0.18,0.18,0.55), "
                   "(-0.18,0.18,0.85),(0.18,0.18,0.85),(0.18,0.18,0.55),(-0.18,0.18,0.55), "
                   "(-0.18,-0.18,0.55),(0.18,-0.18,0.55),(0.18,-0.18,0.85),(-0.18,-0.18,0.85), "
                   "(0.18,-0.18,0.85),(0.18,-0.18,0.55),(0.18,0.18,0.55),(0.18,0.18,0.85), "
                   "(-0.18,-0.18,0.55),(-0.18,-0.18,0.85),(-0.18,0.18,0.85),(-0.18,0.18,0.55)]\n"
                   "    }\n"
                   "}\n";
        }

        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 1280u, 720u);
        Scene scene;
        REQUIRE(scene.load(tmpUsda.string()));
        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::Albedo);
        h.activeFovY = 45.0f;
        h.activeNear = 0.05f;
        h.activeFar = 100.0f;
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
        SPDLOG_INFO("Maya Visual Track(+100,+75): obj ({:.1f},{:.1f}) -> ({:.1f},{:.1f})", allBase.cx, allBase.cy,
                    allTrack.cx, allTrack.cy);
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

TEST_CASE("Dynamic Viewport Resize: Multi-resolution resize, 0x0 minimize/restore & live variant switch with ImGui & "
          "zero VMA VRAM leak",
          "[lumen_gi][resize][vram][p0]") {
    auto& guard = usd_vk::test::GlfwProcessGuard::instance();
    if (!guard.isAvailable()) {
        SKIP("No display / GLFW Vulkan support available");
    }

    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_VISIBLE, GLFW_TRUE);
    glfwWindowHint(GLFW_FOCUSED, GLFW_FALSE);
    glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_FALSE);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);

    GLFWwindow* window = glfwCreateWindow(960, 540, "DynamicResizeTest", nullptr, nullptr);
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
            ren.setOverlayRenderCallback(nullptr);
            ren.setSwapchainRecreatedCallback(nullptr);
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
        }
    } cleanupGuard{context, renderer, imguiRenderer, imguiCtx, window};

    REQUIRE(context.initialize(window, /*enableValidationLayers=*/true));

    usd_vk::LumenGISettings settings{};
    settings.renderMode = usd_vk::RenderMode::LumenGI;
    settings.debugView = usd_vk::DebugView::Final;
    settings.tonemapMode = usd_vk::TonemapMode::ACES;
    renderer.setGISettings(settings);
    REQUIRE(renderer.initialize(context));

    Camera camera;
    int initFbW = 960, initFbH = 540;
    glfwGetFramebufferSize(window, &initFbW, &initFbH);
    const uint32_t baseW = static_cast<uint32_t>(std::max(1, initFbW));
    const uint32_t baseH = static_cast<uint32_t>(std::max(1, initFbH));
    camera.setViewportSize(baseW, baseH);
    renderer.setCamera(&camera);

    // Use Scene 04 (113 instances + USD VariantSets) so we exercise BOTH swapchain resize AND live setVariantSelection!
    Scene scene;
    REQUIRE(scene.load(scenePath("04_usd_composition_instancing.usda").string()));
    const auto variantSets = scene.getVariantSets();
    REQUIRE_FALSE(variantSets.empty());
    renderer.setScene(&scene);

    // Position camera cleanly from Scene 04 MainCamera using EXACT cam.fovYDegrees (never fovXDegrees!)
    {
        const auto& cams = scene.getCameras();
        REQUIRE_FALSE(cams.empty());
        const SceneCamera& cam = cams[0];
        const glm::vec3 center = 0.5f * (scene.getMinBounds() + scene.getMaxBounds());
        const float focusDist = std::clamp(glm::dot(center - cam.position, cam.forward), 0.5f, 100.0f);
        camera.setFromPose(cam.position, cam.position + cam.forward * focusDist, cam.up);
        renderer.setCameraLens(std::clamp(cam.fovYDegrees, 10.0f, 150.0f), std::max(cam.nearClip, 0.01f),
                               std::max(cam.farClip, 100.0f));
    }

    // Initialize full Dear ImGui context + Vulkan renderer + UI so resize exercises ImGuiRenderer::onSwapchainRecreated
    REQUIRE(imguiCtx.initialize(window, /*enableIniPersistence=*/false));

    const VulkanSwapchain& initialSwapchain = context.getSwapchain();
    REQUIRE(imguiRenderer.initialize(context, initialSwapchain.getRenderPass(),
                                     std::max(initialSwapchain.getMinImageCount(), 2u),
                                     initialSwapchain.getImageCount(), 0));
    renderer.setOverlayRenderCallback(
        [&imguiRenderer](vk::CommandBuffer cmd) { imguiRenderer.renderDrawData(cmd, nullptr); });
    renderer.setSwapchainRecreatedCallback([&imguiRenderer](vk::RenderPass rp, uint32_t minCount, uint32_t count) {
        imguiRenderer.onSwapchainRecreated(rp, minCount, count);
    });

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

    auto resizeAndVerify = [&](uint32_t reqW, uint32_t reqH, bool verifyCapture) {
        glfwSetWindowSize(window, static_cast<int>(reqW), static_cast<int>(reqH));
        for (int attempt = 0; attempt < 25; ++attempt) {
            glfwPollEvents();
            int fbW = 0, fbH = 0;
            glfwGetFramebufferSize(window, &fbW, &fbH);
            if (fbW == static_cast<int>(reqW) && fbH == static_cast<int>(reqH)) {
                break;
            }
            glfwWaitEventsTimeout(0.008);
        }
        int actualFbW = 0, actualFbH = 0;
        glfwGetFramebufferSize(window, &actualFbW, &actualFbH);
        REQUIRE(actualFbW > 0);
        REQUIRE(actualFbH > 0);
        const uint32_t actW = static_cast<uint32_t>(actualFbW);
        const uint32_t actH = static_cast<uint32_t>(actualFbH);

        renderer.notifyFramebufferResized(actW, actH);
        renderWithImGui(2u);

        const vk::Extent2D swapExt = context.getSwapchain().getExtent();
        REQUIRE(swapExt.width == actW);
        REQUIRE(swapExt.height == actH);
        REQUIRE(camera.getViewportWidth() == actW);
        REQUIRE(camera.getViewportHeight() == actH);
        REQUIRE(camera.getAspectRatio() ==
                Catch::Approx(static_cast<float>(actW) / static_cast<float>(actH)).margin(1e-4f));

        if (verifyCapture) {
            uint32_t capW = 0, capH = 0;
            std::vector<float> hdr;
            REQUIRE(renderer.captureLinearHDR(context, capW, capH, hdr));
            REQUIRE(capW == actW);
            REQUIRE(capH == actH);

            const ImageStats stats = analyzeRect(hdr, capW, capH, 0, 0, capW, capH);
            REQUIRE(stats.nonFiniteCount == 0u);
            REQUIRE(stats.meanLuminance > 0.01f);
        }
        REQUIRE(context.getValidationErrorCount() == 0u);
    };

    // 1. Steady-state baseline at baseW x baseH (warm-up 4 frames so transient scratch/cache settles)
    renderWithImGui(4u);
    {
        uint32_t w = 0, hgt = 0;
        std::vector<float> hdr;
        REQUIRE(renderer.captureLinearHDR(context, w, hgt, hdr));
        REQUIRE(w == baseW);
        REQUIRE(hgt == baseH);
        const ImageStats s = analyzeRect(hdr, w, hgt, 0, 0, w, hgt);
        REQUIRE(s.nonFiniteCount == 0u);
        REQUIRE(s.meanLuminance > 0.01f);
    }
    context.waitIdle();

    VmaTotalStatistics baseVma{};
    vmaCalculateStatistics(context.getVmaAllocator(), &baseVma);
    const uint32_t baseAllocCount = baseVma.total.statistics.allocationCount;
    const VkDeviceSize baseAllocBytes = baseVma.total.statistics.allocationBytes;
    REQUIRE(baseAllocCount > 0u);
    REQUIRE(baseAllocBytes > 0u);

    // Pick a shadingVariant VariantSet for interleaved live variant switches
    const usd_vk::SceneVariantSetInfo* targetVS = nullptr;
    for (const auto& vs : variantSets) {
        if (vs.variants.size() >= 2u) {
            targetVS = &vs;
            if (vs.variantSetName == "shadingVariant")
                break;
        }
    }
    REQUIRE(targetVS != nullptr);
    const std::string origVariant = targetVS->currentSelection;

    // 2. Execute 15 resize cycles across diverse aspect ratios + 0x0 minimize/restore + live setVariantSelection()
    const std::array<std::pair<uint32_t, uint32_t>, 15> resizeCycle = {{
        {640u, 360u},
        {1152u, 480u},
        {500u, 700u},
        {800u, 600u},
        {1024u, 576u},
        {720u, 480u},
        {960u, 540u},
        {640u, 480u},
        {1200u, 600u},
        {540u, 640u},
        {854u, 480u},
        {1024u, 640u},
        {640u, 360u},
        {800u, 500u},
        {baseW, baseH},
    }};

    for (size_t i = 0; i < resizeCycle.size(); ++i) {
        const auto [rw, rh] = resizeCycle[i];
        resizeAndVerify(rw, rh, (i == 0u || i == 2u || i == 7u || i == 14u));

        // Toggle USD variant live every 3 cycles to verify old BLAS/VB/textures are evicted with 0 VMA leaks
        if (i % 3u == 1u) {
            const std::string& nextVar = targetVS->variants[(i / 3u) % targetVS->variants.size()];
            REQUIRE(scene.setVariantSelection(targetVS->primPath, targetVS->variantSetName, nextVar));
            renderWithImGui(2u);
        }

        // Interleave 0x0 minimize -> skip rendering -> restore cleanly
        if (i == 4u || i == 10u) {
            renderer.notifyFramebufferResized(0u, 0u);
            REQUIRE(renderer.isMinimized());
            REQUIRE_FALSE(renderer.handleResize(context));
            for (int m = 0; m < 3; ++m) {
                REQUIRE_NOTHROW(renderer.render(context, 0.0f));
            }
            REQUIRE(context.getValidationErrorCount() == 0u);
        }
    }

    // 3. Restore original variant & exact baseline extent, sync GPU, and verify ZERO VMA VRAM leak!
    REQUIRE(scene.setVariantSelection(targetVS->primPath, targetVS->variantSetName, origVariant));
    resizeAndVerify(baseW, baseH, /*verifyCapture=*/true);
    REQUIRE_FALSE(renderer.isMinimized());
    renderWithImGui(2u);
    context.waitIdle();

    VmaTotalStatistics afterVma{};
    vmaCalculateStatistics(context.getVmaAllocator(), &afterVma);
    const uint32_t afterAllocCount = afterVma.total.statistics.allocationCount;
    const VkDeviceSize afterAllocBytes = afterVma.total.statistics.allocationBytes;

    const double baseMiB = static_cast<double>(baseAllocBytes) / (1024.0 * 1024.0);
    const double afterMiB = static_cast<double>(afterAllocBytes) / (1024.0 * 1024.0);
    const int64_t deltaAllocs = static_cast<int64_t>(afterAllocCount) - static_cast<int64_t>(baseAllocCount);
    const int64_t deltaBytes = static_cast<int64_t>(afterAllocBytes) - static_cast<int64_t>(baseAllocBytes);
    SPDLOG_INFO("15-Cycle Resize + Variant VMA Check: base={} allocs ({:.2f} MiB) -> after={} allocs ({:.2f} MiB), "
                "delta={} allocs ({:+.2f} MiB)",
                baseAllocCount, baseMiB, afterAllocCount, afterMiB, deltaAllocs,
                static_cast<double>(deltaBytes) / (1024.0 * 1024.0));

    // Strict zero-leak check: no leaked VMA allocations and bytes within 2 MiB tolerance
    REQUIRE(afterAllocCount <= baseAllocCount);
    REQUIRE(afterAllocBytes <= baseAllocBytes + 2ull * 1024ull * 1024ull);
    REQUIRE(context.getValidationErrorCount() == 0u);
}

// ============================================================================
// Test 9: Scene 06 — UsdGeomBasisCurves, UsdGeomPoints & 3D Volumetric Raymarching
// ============================================================================

TEST_CASE("Lumen GI Scene 06: BasisCurves, Points & Volumetric Cloud Plume (ON vs OFF scattering delta)",
          "[lumen_gi][scene06][volumetrics]") {
    HeadlessHarness h;
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false);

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
    const ImageStats curvesROI = sampleWorldROI(hdrVolOn, w, hgt, vp, glm::vec3(-1.20f, 0.55f, 0.15f), 28);
    const ImageStats pointsROI = sampleWorldROI(hdrVolOn, w, hgt, vp, glm::vec3(0.00f, 1.15f, 0.20f), 28);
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
    const ImageStats fullOff = analyzeRect(hdrVolOff, w, hgt, 0, 0, w, hgt);
    const ImageStats volumeOffROI = sampleWorldROI(hdrVolOff, w, hgt, vp, glm::vec3(1.25f, 1.15f, -0.15f), 36);
    REQUIRE(fullOff.nonFiniteCount == 0u);

    const float lumDelta = std::abs(volumeOnROI.meanLuminance - volumeOffROI.meanLuminance);
    const float rgbDelta = glm::length(volumeOnROI.mean - volumeOffROI.mean);
    SPDLOG_INFO("Scene06 Volumetrics ON vs OFF CloudPlume ROI: ON=({:.4f},{:.4f},{:.4f} lum={:.4f}) vs "
                "OFF=({:.4f},{:.4f},{:.4f} lum={:.4f}) deltaLum={:.4f}",
                volumeOnROI.mean.r, volumeOnROI.mean.g, volumeOnROI.mean.b, volumeOnROI.meanLuminance,
                volumeOffROI.mean.r, volumeOffROI.mean.g, volumeOffROI.mean.b, volumeOffROI.meanLuminance, lumDelta);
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
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false);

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
    SPDLOG_INFO("Scene04 GPU Culling ON: instances={}, visible={}/{}, meanLum={:.4f}", scene.getInstanceCount(),
                cullStats.visibleInstances, cullStats.totalInstances, statsOn.meanLuminance);
    REQUIRE(statsOn.nonFiniteCount == 0u);
    REQUIRE(statsOn.meanLuminance > 0.02f);
    REQUIRE(cullStats.totalInstances >= 113u);
    REQUIRE(cullStats.visibleInstances > 0u);

    // GPU Frustum Culling OFF
    h.renderer.setGpuCullingEnabled(false);
    h.renderer.resetTemporalHistory();
    h.renderFrames(12, 0.0f);

    uint32_t wOff = 0u, hOff = 0u;
    std::vector<float> hdrCullOff;
    REQUIRE(h.renderer.captureLinearHDR(h.context, wOff, hOff, hdrCullOff));
    REQUIRE(wOff == w);
    REQUIRE(hOff == hgt);
    const ImageStats statsOff = analyzeRect(hdrCullOff, wOff, hOff, 0, 0, wOff, hOff);
    REQUIRE(statsOff.nonFiniteCount == 0u);
    REQUIRE(statsOff.meanLuminance > 0.02f);

    // Verify full-frame spatial per-pixel & 16x9 tile-grid radiometric parity (catches mis-culling/spatial shifts)
    const HdrParityStats cullParity = compareHdrSpatialParity(hdrCullOn, hdrCullOff, w, hgt, 16u, 9u);
    SPDLOG_INFO("Scene04 GPU Culling ON vs OFF parity: meanLum=({:.4f} vs {:.4f}, d={:.5f}), "
                "rgbMAE={:.5f}, relRgbMAE={:.5f}, lumMAE={:.5f}, worstTile({},{})=(dLum={:.5f}, dRgb={:.5f}, "
                "tileRgbMAE={:.5f}, tileRelRgbMAE={:.5f})",
                statsOn.meanLuminance, statsOff.meanLuminance, cullParity.meanLumDelta, cullParity.rgbMae,
                cullParity.relRgbMae, cullParity.lumMae, cullParity.worstTileX, cullParity.worstTileY,
                cullParity.worstTileMeanLumDelta, cullParity.worstTileMeanRgbDelta, cullParity.worstTileRgbMae,
                cullParity.worstTileRelRgbMae);
    REQUIRE(cullParity.nonFiniteCount == 0u);
    REQUIRE(cullParity.validPixelCount == w * hgt);
    REQUIRE(cullParity.tileCount == 144u);
    CHECK(cullParity.meanLumDelta < 0.01);
    CHECK(cullParity.rgbMae < 0.01);
    CHECK(cullParity.relRgbMae < 0.03);
    CHECK(cullParity.lumMae < 0.01);
    CHECK(cullParity.worstTileMeanLumDelta < 0.02);
    CHECK(cullParity.worstTileMeanRgbDelta < 0.02);
    CHECK(cullParity.worstTileRgbMae < 0.025);
    CHECK(cullParity.worstTileRelRgbMae < 0.08);

    REQUIRE(h.context.getValidationErrorCount() == 0u);
}

// ============================================================================
// Test 11: Scene 03 — Live MaterialX Custom G-Buffer Shaders
// ============================================================================

TEST_CASE("Lumen GI Scene 03: Live MaterialX custom G-Buffer shaders procedural variance",
          "[lumen_gi][scene03][materialx_live]") {
    HeadlessHarness h;
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false);

    Scene scene;
    REQUIRE(scene.load(scenePath("03_materialx_nodegraph_showcase.usda").string()));
    h.renderer.setMaterialXLiveShadersEnabled(true);
    h.renderer.setScene(&scene);
    h.applySceneCamera(scene, 0);

    h.renderFrames(16, 0.0f);

    const usd_vk::LumenGIStats giStats = h.renderer.getGIStats();
    REQUIRE(giStats.proceduralMaterialCount >= 4u);

    // Directly verify live MaterialX G-Buffer pipeline specialization produces > 0 real vk::Pipelines
    // (catches any silent fallback to baked textures!)
    {
        usd_vk::SceneGpuBridge verifyBridge;
        usd_vk::LumenGIPipeline verifyPipe;
        REQUIRE(verifyBridge.initialize(h.context));
        verifyBridge.setMaterialXLiveShadersEnabled(true);
        verifyBridge.syncScene(h.context, &scene);
        REQUIRE(verifyBridge.getMaterialCount() > 0u);
        REQUIRE(verifyPipe.initialize(h.context, h.context.getSwapchain().getRenderPass(), vk::Extent2D{320u, 180u}));

        uint32_t liveMtlxPipelineCount = 0u;
        const uint32_t matCount = verifyBridge.getMaterialCount();
        for (uint32_t m = 0u; m < matCount; ++m) {
            if (verifyBridge.hasLiveMaterialXShader(m)) {
                vk::Pipeline livePipe = verifyBridge.getMaterialGBufferPipeline(
                    h.context, m, verifyPipe.getGBufferRenderPass(), verifyPipe.getGBufferPipelineLayout());
                if (static_cast<bool>(livePipe)) {
                    ++liveMtlxPipelineCount;
                }
            }
        }
        SPDLOG_INFO("Scene03 Live MaterialX G-Buffer pipelines compiled: {} / {} materials", liveMtlxPipelineCount,
                    matCount);
        REQUIRE(liveMtlxPipelineCount >= 4u);

        h.context.waitIdle();
        verifyPipe.cleanup(h.context);
        verifyBridge.cleanup(h.context);
    }

    uint32_t w = 0, hgt = 0;
    std::vector<float> hdr;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdr));

    const ImageStats full = analyzeRect(hdr, w, hgt, 0, 0, w, hgt);
    REQUIRE(full.nonFiniteCount == 0u);
    REQUIRE(full.meanLuminance > 0.02f);

    const glm::mat4 vp = h.currentViewProj(w, hgt);
    const float pedestalXs[4] = {-3.0f, -1.0f, 1.0f, 3.0f};
    for (int i = 0; i < 4; ++i) {
        const ImageStats cubeStats =
            sampleWorldROI(hdr, w, hgt, vp, glm::vec3(pedestalXs[i] - 0.22f, 0.45f, 0.35f), 20);
        const ImageStats sphereStats =
            sampleWorldROI(hdr, w, hgt, vp, glm::vec3(pedestalXs[i] + 0.24f, 0.82f, 0.10f), 20);
        const float combinedStd = cubeStats.lumaStddev + sphereStats.lumaStddev;
        SPDLOG_INFO("Scene03 LiveMtlX Pedestal {}: cubeLum={:.4f} std={:.4f} | sphereLum={:.4f} std={:.4f}", i,
                    cubeStats.meanLuminance, cubeStats.lumaStddev, sphereStats.meanLuminance, sphereStats.lumaStddev);
        CHECK(cubeStats.meanLuminance + sphereStats.meanLuminance > 0.04f);
        CHECK(combinedStd > 0.015f);
    }

    REQUIRE(h.context.getValidationErrorCount() == 0u);
}

// ============================================================================
// Test 12: Full Wave 2 Feature Matrix Smoke (TAAU 0.67x, GPU Skinning+BLAS Refit,
//          Async Compute, MT Recording, captureTonemappedRGBA8 & saveScreenshotEXR)
// ============================================================================

TEST_CASE("Lumen GI Feature Matrix: TAAU 0.67x, GPU tonemap.frag, GPU Skinning+BLAS Refit, Async Compute, MT "
          "Recording, RGBA8 & EXR",
          "[lumen_gi][feature_matrix]") {
    HeadlessHarness h;
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false);

    // --- Part A: TAAU 0.67x Upscaling + captureTonemappedRGBA8 + saveScreenshotEXR on Scene 01 ---
    {
        Scene scene;
        REQUIRE(scene.load(scenePath("01_cornell_box_gi.usda").string()));
        h.renderer.setScene(&scene);
        h.applySceneCamera(scene, 0);

        h.renderer.setUpscalerConfig(usd_vk::UpscalerConfig{usd_vk::UpscalerBackend::BuiltinTAAU, 0.67f, 0.25f, true});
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
            if (rgbaAces[i] != rgbaAgx[i])
                ++diffBytes;
        }
        REQUIRE(diffBytes > 50000u);
        h.renderer.setTonemapMode(usd_vk::TonemapMode::ACES);

        // GPU tonemap.frag verification: execute compiled tonemap.vert.spv + tonemap.frag.spv directly
        // on the GPU into an offscreen SRGB render target for ACES (0), AgX (1), and None (2) and read back pixels!
        {
            constexpr uint32_t kTmW = 128u;
            constexpr uint32_t kTmH = 64u;
            vk::Device dev = h.context.getDevice();
            VmaAllocator alloc = h.context.getVmaAllocator();

            std::vector<float> hdrRamp(static_cast<size_t>(kTmW) * kTmH * 4u);
            for (uint32_t y = 0; y < kTmH; ++y) {
                for (uint32_t x = 0; x < kTmW; ++x) {
                    const float u = static_cast<float>(x) / static_cast<float>(kTmW - 1u);
                    const float v = static_cast<float>(y) / static_cast<float>(kTmH - 1u);
                    const float intensity = 0.05f + 10.0f * u * u;
                    const size_t idx = (static_cast<size_t>(y) * kTmW + x) * 4u;
                    hdrRamp[idx + 0u] = intensity * (0.3f + 0.7f * (1.0f - v));
                    hdrRamp[idx + 1u] = intensity * (0.25f + 0.65f * v);
                    hdrRamp[idx + 2u] = intensity * (0.15f + 0.85f * std::abs(v - 0.5f) * 2.0f);
                    hdrRamp[idx + 3u] = 1.0f;
                }
            }

            VkImageCreateInfo hdrInfo{};
            hdrInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            hdrInfo.imageType = VK_IMAGE_TYPE_2D;
            hdrInfo.format = VK_FORMAT_R32G32B32A32_SFLOAT;
            hdrInfo.extent = {kTmW, kTmH, 1u};
            hdrInfo.mipLevels = 1u;
            hdrInfo.arrayLayers = 1u;
            hdrInfo.samples = VK_SAMPLE_COUNT_1_BIT;
            hdrInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
            hdrInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            hdrInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            hdrInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VmaAllocationCreateInfo devAllocInfo{};
            devAllocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            VkImage rawHdrImg = VK_NULL_HANDLE;
            VmaAllocation hdrAlloc = VK_NULL_HANDLE;
            REQUIRE(vmaCreateImage(alloc, &hdrInfo, &devAllocInfo, &rawHdrImg, &hdrAlloc, nullptr) == VK_SUCCESS);
            vk::Image hdrImg(rawHdrImg);

            usd_vk::VulkanBuffer hdrStage;
            const vk::DeviceSize hdrBytes = hdrRamp.size() * sizeof(float);
            REQUIRE(hdrStage.createVma(
                h.context, hdrBytes, vk::BufferUsageFlagBits::eTransferSrc, VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT));
            REQUIRE(vmaCopyMemoryToAllocation(alloc, hdrRamp.data(), hdrStage.getAllocation(), 0, hdrBytes) ==
                    VK_SUCCESS);

            {
                vk::CommandBuffer cmd = h.context.beginSingleTimeCommands();
                vk::ImageMemoryBarrier toDst{};
                toDst.setOldLayout(vk::ImageLayout::eUndefined)
                    .setNewLayout(vk::ImageLayout::eTransferDstOptimal)
                    .setDstAccessMask(vk::AccessFlagBits::eTransferWrite)
                    .setImage(hdrImg)
                    .setSubresourceRange({vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u});
                cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe, vk::PipelineStageFlagBits::eTransfer, {}, 0u,
                                    nullptr, 0u, nullptr, 1u, &toDst);
                vk::BufferImageCopy cp{};
                cp.setImageSubresource({vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u}).setImageExtent({kTmW, kTmH, 1u});
                cmd.copyBufferToImage(hdrStage.getBuffer(), hdrImg, vk::ImageLayout::eTransferDstOptimal, 1u, &cp);
                vk::ImageMemoryBarrier toRead{};
                toRead.setOldLayout(vk::ImageLayout::eTransferDstOptimal)
                    .setNewLayout(vk::ImageLayout::eShaderReadOnlyOptimal)
                    .setSrcAccessMask(vk::AccessFlagBits::eTransferWrite)
                    .setDstAccessMask(vk::AccessFlagBits::eShaderRead)
                    .setImage(hdrImg)
                    .setSubresourceRange({vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u});
                cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eFragmentShader,
                                    {}, 0u, nullptr, 0u, nullptr, 1u, &toRead);
                REQUIRE(h.context.endSingleTimeCommands(cmd));
            }
            hdrStage.cleanup(h.context);

            vk::ImageView hdrView;
            vk::ImageViewCreateInfo hdrVi{{},
                                          hdrImg,
                                          vk::ImageViewType::e2D,
                                          vk::Format::eR32G32B32A32Sfloat,
                                          {},
                                          {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u}};
            REQUIRE(dev.createImageView(&hdrVi, nullptr, &hdrView) == vk::Result::eSuccess);

            vk::Sampler hdrSampler;
            vk::SamplerCreateInfo sInfo{};
            sInfo.setMagFilter(vk::Filter::eNearest)
                .setMinFilter(vk::Filter::eNearest)
                .setAddressModeU(vk::SamplerAddressMode::eClampToEdge)
                .setAddressModeV(vk::SamplerAddressMode::eClampToEdge);
            REQUIRE(dev.createSampler(&sInfo, nullptr, &hdrSampler) == vk::Result::eSuccess);

            VkImageCreateInfo outInfo{};
            outInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            outInfo.imageType = VK_IMAGE_TYPE_2D;
            outInfo.format = VK_FORMAT_R8G8B8A8_SRGB;
            outInfo.extent = {kTmW, kTmH, 1u};
            outInfo.mipLevels = 1u;
            outInfo.arrayLayers = 1u;
            outInfo.samples = VK_SAMPLE_COUNT_1_BIT;
            outInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
            outInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            outInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            outInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VkImage rawOutImg = VK_NULL_HANDLE;
            VmaAllocation outAlloc = VK_NULL_HANDLE;
            REQUIRE(vmaCreateImage(alloc, &outInfo, &devAllocInfo, &rawOutImg, &outAlloc, nullptr) == VK_SUCCESS);
            vk::Image outImg(rawOutImg);

            vk::ImageView outView;
            vk::ImageViewCreateInfo outVi{{},
                                          outImg,
                                          vk::ImageViewType::e2D,
                                          vk::Format::eR8G8B8A8Srgb,
                                          {},
                                          {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u}};
            REQUIRE(dev.createImageView(&outVi, nullptr, &outView) == vk::Result::eSuccess);

            vk::AttachmentDescription att{};
            att.setFormat(vk::Format::eR8G8B8A8Srgb)
                .setSamples(vk::SampleCountFlagBits::e1)
                .setLoadOp(vk::AttachmentLoadOp::eClear)
                .setStoreOp(vk::AttachmentStoreOp::eStore)
                .setInitialLayout(vk::ImageLayout::eUndefined)
                .setFinalLayout(vk::ImageLayout::eTransferSrcOptimal);
            vk::AttachmentReference cRef{0u, vk::ImageLayout::eColorAttachmentOptimal};
            vk::SubpassDescription sp{};
            sp.setPipelineBindPoint(vk::PipelineBindPoint::eGraphics)
                .setColorAttachmentCount(1u)
                .setPColorAttachments(&cRef);
            vk::RenderPassCreateInfo rpI{{}, 1u, &att, 1u, &sp};
            vk::RenderPass tmRp;
            REQUIRE(dev.createRenderPass(&rpI, nullptr, &tmRp) == vk::Result::eSuccess);

            vk::FramebufferCreateInfo fbI{{}, tmRp, 1u, &outView, kTmW, kTmH, 1u};
            vk::Framebuffer tmFb;
            REQUIRE(dev.createFramebuffer(&fbI, nullptr, &tmFb) == vk::Result::eSuccess);

            vk::DescriptorSetLayoutBinding tmBind{0u, vk::DescriptorType::eCombinedImageSampler, 1u,
                                                  vk::ShaderStageFlagBits::eFragment};
            vk::DescriptorSetLayoutCreateInfo dslI{{}, 1u, &tmBind};
            vk::DescriptorSetLayout tmDsl;
            REQUIRE(dev.createDescriptorSetLayout(&dslI, nullptr, &tmDsl) == vk::Result::eSuccess);

            vk::DescriptorPoolSize poolSz{vk::DescriptorType::eCombinedImageSampler, 1u};
            vk::DescriptorPoolCreateInfo dpI{{}, 1u, 1u, &poolSz};
            vk::DescriptorPool tmPool;
            REQUIRE(dev.createDescriptorPool(&dpI, nullptr, &tmPool) == vk::Result::eSuccess);
            vk::DescriptorSetAllocateInfo dsAI{tmPool, 1u, &tmDsl};
            vk::DescriptorSet tmDs;
            REQUIRE(dev.allocateDescriptorSets(&dsAI, &tmDs) == vk::Result::eSuccess);
            vk::DescriptorImageInfo dii{hdrSampler, hdrView, vk::ImageLayout::eShaderReadOnlyOptimal};
            vk::WriteDescriptorSet wds{tmDs, 0u, 0u, 1u, vk::DescriptorType::eCombinedImageSampler, &dii};
            dev.updateDescriptorSets(1u, &wds, 0u, nullptr);

            struct TonemapPush {
                float exposure;
                uint32_t tonemapMode;
                uint32_t debugView;
                uint32_t pad;
            };
            vk::PushConstantRange pcRange{vk::ShaderStageFlagBits::eFragment, 0u, sizeof(TonemapPush)};
            vk::PipelineLayoutCreateInfo plI{{}, 1u, &tmDsl, 1u, &pcRange};
            vk::PipelineLayout tmPl;
            REQUIRE(dev.createPipelineLayout(&plI, nullptr, &tmPl) == vk::Result::eSuccess);

            usd_vk::Shader vertShader, fragShader;
            REQUIRE(vertShader.loadFromSPIRV(h.context, std::string(TEST_SHADER_DIR) + "/tonemap.vert.spv",
                                             usd_vk::Shader::Stage::Vertex));
            REQUIRE(fragShader.loadFromSPIRV(h.context, std::string(TEST_SHADER_DIR) + "/tonemap.frag.spv",
                                             usd_vk::Shader::Stage::Fragment));

            std::array<vk::PipelineShaderStageCreateInfo, 2> stages = {{
                {{}, vk::ShaderStageFlagBits::eVertex, vertShader.getModule(), "main"},
                {{}, vk::ShaderStageFlagBits::eFragment, fragShader.getModule(), "main"},
            }};
            vk::PipelineVertexInputStateCreateInfo viState{};
            vk::PipelineInputAssemblyStateCreateInfo iaState{{}, vk::PrimitiveTopology::eTriangleList};
            vk::Viewport vpTm{0.0f, 0.0f, static_cast<float>(kTmW), static_cast<float>(kTmH), 0.0f, 1.0f};
            vk::Rect2D scTm{{0, 0}, {kTmW, kTmH}};
            vk::PipelineViewportStateCreateInfo vpState{{}, 1u, &vpTm, 1u, &scTm};
            vk::PipelineRasterizationStateCreateInfo rsState{};
            rsState.setPolygonMode(vk::PolygonMode::eFill).setCullMode(vk::CullModeFlagBits::eNone).setLineWidth(1.0f);
            vk::PipelineMultisampleStateCreateInfo msState{};
            msState.setRasterizationSamples(vk::SampleCountFlagBits::e1);
            vk::PipelineColorBlendAttachmentState cbAtt{};
            cbAtt.setColorWriteMask(vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                                    vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA);
            vk::PipelineColorBlendStateCreateInfo cbState{{}, VK_FALSE, vk::LogicOp::eCopy, 1u, &cbAtt};
            vk::GraphicsPipelineCreateInfo gpI{};
            gpI.setStageCount(2u)
                .setPStages(stages.data())
                .setPVertexInputState(&viState)
                .setPInputAssemblyState(&iaState)
                .setPViewportState(&vpState)
                .setPRasterizationState(&rsState)
                .setPMultisampleState(&msState)
                .setPColorBlendState(&cbState)
                .setLayout(tmPl)
                .setRenderPass(tmRp);
            vk::Pipeline tmPipe;
            REQUIRE(dev.createGraphicsPipelines(nullptr, 1u, &gpI, nullptr, &tmPipe) == vk::Result::eSuccess);

            const vk::DeviceSize outBytes = static_cast<vk::DeviceSize>(kTmW) * kTmH * 4u;
            usd_vk::VulkanBuffer readBuf;
            REQUIRE(readBuf.createVma(h.context, outBytes,
                                      vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc,
                                      VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT));

            auto runGpuTonemap = [&](uint32_t mode) -> std::vector<uint8_t> {
                vk::CommandBuffer cmd = h.context.beginSingleTimeCommands();
                vk::ClearValue clearVal(vk::ClearColorValue(std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}));
                vk::RenderPassBeginInfo rpb{tmRp, tmFb, {{0, 0}, {kTmW, kTmH}}, 1u, &clearVal};
                cmd.beginRenderPass(&rpb, vk::SubpassContents::eInline);
                cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, tmPipe);
                cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, tmPl, 0u, 1u, &tmDs, 0u, nullptr);
                TonemapPush pc{1.0f, mode, 0u, 0u};
                cmd.pushConstants(tmPl, vk::ShaderStageFlagBits::eFragment, 0u, sizeof(pc), &pc);
                cmd.draw(3u, 1u, 0u, 0u);
                cmd.endRenderPass();

                vk::BufferImageCopy cp{};
                cp.setImageSubresource({vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u}).setImageExtent({kTmW, kTmH, 1u});
                cmd.copyImageToBuffer(outImg, vk::ImageLayout::eTransferSrcOptimal, readBuf.getBuffer(), 1u, &cp);
                REQUIRE(h.context.endSingleTimeCommands(cmd));

                std::vector<uint8_t> px(static_cast<size_t>(outBytes));
                REQUIRE(readBuf.readback(h.context, px.data(), outBytes, 0u));
                return px;
            };

            const auto gpuAces = runGpuTonemap(0u);
            const auto gpuAgx = runGpuTonemap(1u);
            const auto gpuNone = runGpuTonemap(2u);

            uint32_t diffAcesAgx = 0u, diffAcesNone = 0u, diffAgxNone = 0u;
            uint32_t noneClippedCount = 0u, acesRolledOffCount = 0u, agxRolledOffCount = 0u;
            for (uint32_t y = 0; y < kTmH; ++y) {
                for (uint32_t x = 0; x < kTmW; ++x) {
                    const size_t i = (static_cast<size_t>(y) * kTmW + x) * 4u;
                    if (std::abs(int(gpuAces[i]) - int(gpuAgx[i])) > 2 ||
                        std::abs(int(gpuAces[i + 1]) - int(gpuAgx[i + 1])) > 2)
                        ++diffAcesAgx;
                    if (std::abs(int(gpuAces[i]) - int(gpuNone[i])) > 4)
                        ++diffAcesNone;
                    if (std::abs(int(gpuAgx[i]) - int(gpuNone[i])) > 4)
                        ++diffAgxNone;
                    if (x > (kTmW * 2u) / 3u && x < (kTmW * 4u) / 5u) {
                        if (gpuNone[i] == 255u)
                            ++noneClippedCount;
                        if (gpuAces[i] < 252u)
                            ++acesRolledOffCount;
                        if (gpuAgx[i] < 252u)
                            ++agxRolledOffCount;
                    }
                }
            }
            SPDLOG_INFO("GPU tonemap.frag verify: diff(ACES,AgX)={}, diff(ACES,None)={}, diff(AgX,None)={}, "
                        "noneClip={}, acesRoll={}, agxRoll={}",
                        diffAcesAgx, diffAcesNone, diffAgxNone, noneClippedCount, acesRolledOffCount,
                        agxRolledOffCount);
            REQUIRE(diffAcesAgx > 1500u);
            REQUIRE(diffAcesNone > 1500u);
            REQUIRE(diffAgxNone > 1500u);
            REQUIRE(noneClippedCount > 200u);
            REQUIRE(acesRolledOffCount > 200u);
            REQUIRE(agxRolledOffCount > 200u);

            readBuf.cleanup(h.context);
            dev.destroyPipeline(tmPipe);
            vertShader.cleanup(h.context);
            fragShader.cleanup(h.context);
            dev.destroyPipelineLayout(tmPl);
            dev.destroyDescriptorPool(tmPool);
            dev.destroyDescriptorSetLayout(tmDsl);
            dev.destroyFramebuffer(tmFb);
            dev.destroyRenderPass(tmRp);
            dev.destroyImageView(outView);
            vmaDestroyImage(alloc, static_cast<VkImage>(outImg), outAlloc);
            dev.destroySampler(hdrSampler);
            dev.destroyImageView(hdrView);
            vmaDestroyImage(alloc, static_cast<VkImage>(hdrImg), hdrAlloc);
        }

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
        h.renderer.setUpscalerConfig(usd_vk::UpscalerConfig{usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true});
    }

    // --- Part B: Async Compute ON + Multi-Threaded Secondary Recording ON vs Sync/Single-Thread Parity on Scene 04 ---
    {
        Scene scene;
        REQUIRE(scene.load(scenePath("04_usd_composition_instancing.usda").string()));
        h.renderer.setGpuCullingEnabled(true);
        h.renderer.setAsyncComputeEnabled(true);
        h.renderer.setMultithreadedRecording(true);
        h.renderer.setScene(&scene);
        h.applySceneCamera(scene, 0);

        h.renderFrames(10, 0.0f);

        REQUIRE(h.renderer.getRecorderWorkerCount() > 1u);

        uint32_t w = 0, hgt = 0;
        std::vector<float> hdrAsyncMT;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrAsyncMT));
        const ImageStats statsAsyncMT = analyzeRect(hdrAsyncMT, w, hgt, 0, 0, w, hgt);
        SPDLOG_INFO("FeatureMatrix AsyncCompute+MTRecording Scene04: meanLum={:.4f}, dedicatedCompute={}, workers={}",
                    statsAsyncMT.meanLuminance, h.renderer.isUsingDedicatedComputeQueue(),
                    h.renderer.getRecorderWorkerCount());
        REQUIRE(statsAsyncMT.nonFiniteCount == 0u);
        REQUIRE(statsAsyncMT.meanLuminance > 0.02f);

        // Compare against Sync + Single-Threaded recording for radiometric parity
        h.renderer.setAsyncComputeEnabled(false);
        h.renderer.setMultithreadedRecording(false);
        h.renderer.resetTemporalHistory();
        h.renderFrames(10, 0.0f);

        uint32_t wSync = 0u, hSync = 0u;
        std::vector<float> hdrSyncST;
        REQUIRE(h.renderer.captureLinearHDR(h.context, wSync, hSync, hdrSyncST));
        REQUIRE(wSync == w);
        REQUIRE(hSync == hgt);
        const ImageStats statsSyncST = analyzeRect(hdrSyncST, wSync, hSync, 0, 0, wSync, hSync);
        REQUIRE(statsSyncST.nonFiniteCount == 0u);

        // Verify full-frame spatial per-pixel & 16x9 tile-grid parity between AsyncCompute+MT and Sync+ST
        const HdrParityStats asyncParity = compareHdrSpatialParity(hdrAsyncMT, hdrSyncST, w, hgt, 16u, 9u);
        SPDLOG_INFO("FeatureMatrix AsyncMT vs SyncST parity: meanLum=({:.4f} vs {:.4f}, d={:.5f}), "
                    "rgbMAE={:.5f}, relRgbMAE={:.5f}, lumMAE={:.5f}, worstTile({},{})=(dLum={:.5f}, dRgb={:.5f}, "
                    "tileRgbMAE={:.5f}, tileRelRgbMAE={:.5f})",
                    statsAsyncMT.meanLuminance, statsSyncST.meanLuminance, asyncParity.meanLumDelta, asyncParity.rgbMae,
                    asyncParity.relRgbMae, asyncParity.lumMae, asyncParity.worstTileX, asyncParity.worstTileY,
                    asyncParity.worstTileMeanLumDelta, asyncParity.worstTileMeanRgbDelta, asyncParity.worstTileRgbMae,
                    asyncParity.worstTileRelRgbMae);
        REQUIRE(asyncParity.nonFiniteCount == 0u);
        REQUIRE(asyncParity.validPixelCount == w * hgt);
        REQUIRE(asyncParity.tileCount == 144u);
        CHECK(asyncParity.meanLumDelta < 0.01);
        CHECK(asyncParity.rgbMae < 0.01);
        CHECK(asyncParity.relRgbMae < 0.03);
        CHECK(asyncParity.lumMae < 0.01);
        CHECK(asyncParity.worstTileMeanLumDelta < 0.02);
        CHECK(asyncParity.worstTileMeanRgbDelta < 0.02);
        CHECK(asyncParity.worstTileRgbMae < 0.025);
        CHECK(asyncParity.worstTileRelRgbMae < 0.08);
    }

    // --- Part C: GPU Compute Skinning + In-Place BLAS Refit on walk_cycle.usda ---
    {
        Scene scene;
        const std::filesystem::path walkPath = std::filesystem::path(TEST_DATA_DIR) / "scenes" / "walk_cycle.usda";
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
            const float d = std::abs(hdrT6[i] - hdrT18[i]) + std::abs(hdrT6[i + 1] - hdrT18[i + 1]) +
                            std::abs(hdrT6[i + 2] - hdrT18[i + 2]);
            absSum += d;
            if (d > 0.05f) {
                ++changedPixels;
            }
        }
        const double meanDiff = absSum / static_cast<double>(static_cast<size_t>(w) * static_cast<size_t>(hgt) * 3u);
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
        image.width = kSize;
        image.height = kSize;
        float* ptrs[3] = {pB.data(), pG.data(), pR.data()};
        image.images = reinterpret_cast<unsigned char**>(ptrs);

        header.num_channels = 3;
        header.channels = static_cast<EXRChannelInfo*>(std::calloc(3, sizeof(EXRChannelInfo)));
        header.pixel_types = static_cast<int*>(std::calloc(3, sizeof(int)));
        header.requested_pixel_types = static_cast<int*>(std::calloc(3, sizeof(int)));
        header.compression_type = TINYEXR_COMPRESSIONTYPE_ZIP;

        const char* names[3] = {"rgb.B", "rgb.G", "rgb.R"};
        for (int i = 0; i < 3; ++i) {
            std::snprintf(header.channels[i].name, sizeof(header.channels[i].name), "%s", names[i]);
            header.pixel_types[i] = TINYEXR_PIXELTYPE_FLOAT;
            header.requested_pixel_types[i] = TINYEXR_PIXELTYPE_HALF;
        }

        const char* err = nullptr;
        const int ret = SaveEXRImageToFile(&image, &header, outPath.string().c_str(), &err);
        if (err)
            FreeEXRErrorMessage(err);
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
                   "        bool inputs:normalize = true\n"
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
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 640u, 480u);

        Scene scene;
        REQUIRE(scene.load(udimUsda.string()));
        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::Albedo);
        h.camera.setUp(glm::vec3(0.0f, 1.0f, 0.0f));
        h.camera.setTarget(glm::vec3(0.0f, 0.0f, 0.0f));
        h.camera.setPosition(glm::vec3(0.0f, 0.0f, 6.0f));
        h.activeFovY = 45.0f;
        h.activeNear = 0.05f;
        h.activeFar = 100.0f;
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

        const ImageStats q1001 = sampleWorldROI(hdrAlb, w, hgt, vp, glm::vec3(-1.05f, 1.05f, 0.0f), 10);
        const ImageStats q1002 = sampleWorldROI(hdrAlb, w, hgt, vp, glm::vec3(1.05f, 1.05f, 0.0f), 10);
        const ImageStats q1011 = sampleWorldROI(hdrAlb, w, hgt, vp, glm::vec3(-1.05f, -1.05f, 0.0f), 10);
        const ImageStats q1111 = sampleWorldROI(hdrAlb, w, hgt, vp, glm::vec3(1.05f, -1.05f, 0.0f), 10);

        SPDLOG_INFO("Multi-UDIM Albedo: 1001=({:.2f},{:.2f},{:.2f}) 1002=({:.2f},{:.2f},{:.2f}) "
                    "1011=({:.2f},{:.2f},{:.2f}) 1111=({:.2f},{:.2f},{:.2f})",
                    q1001.mean.r, q1001.mean.g, q1001.mean.b, q1002.mean.r, q1002.mean.g, q1002.mean.b, q1011.mean.r,
                    q1011.mean.g, q1011.mean.b, q1111.mean.r, q1111.mean.g, q1111.mean.b);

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
                    << "            token outputs:surface.connect = </World/Looks/Mat_" << m
                    << "/PBR.outputs:surface>\n"
                    << "            def Shader \"PBR\" {\n"
                    << "                uniform token info:id = \"UsdPreviewSurface\"\n"
                    << "                color3f inputs:diffuseColor.connect = </World/Looks/Mat_" << m
                    << "/Tex.outputs:rgb>\n"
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
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 240u);

        Scene scene;
        REQUIRE(scene.load(manyUsda.string()));
        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::Albedo);
        h.camera.setUp(glm::vec3(0.0f, 1.0f, 0.0f));
        h.camera.setTarget(glm::vec3(0.0f, 0.0f, 0.0f));
        h.camera.setPosition(glm::vec3(0.0f, 0.0f, 4.0f));
        h.activeFovY = 45.0f;
        h.activeNear = 0.05f;
        h.activeFar = 100.0f;
        h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);

        h.renderFrames(3, 0.0f);

        const usd_vk::LumenGIStats stats = h.renderer.getGIStats();
        SPDLOG_INFO("High-Slot Bindless Test: textures={}, prototypes={}, geoVram={} B", stats.textureCount,
                    stats.prototypeCount, stats.geometryVramBytes);
        REQUIRE(stats.textureCount >= kNumMats + 4u);

        uint32_t w = 0, hgt = 0;
        std::vector<float> hdrAlb;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrAlb));
        const glm::mat4 vp = h.currentViewProj(w, hgt);
        const ImageStats hero = sampleWorldROI(hdrAlb, w, hgt, vp, glm::vec3(0.0f, 0.0f, 0.0f), 12);
        SPDLOG_INFO("High-Slot (>260) Magenta Quad RGB=({:.2f},{:.2f},{:.2f})", hero.mean.r, hero.mean.g, hero.mean.b);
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
          "[lumen_gi][glass][ris][geocache]") {
    namespace fs = std::filesystem;
    ScopedTempDir tmpDirGuard("usd_vk_wave2_tests");
    const fs::path& tmpDir = tmpDirGuard.dir;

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
        bool inputs:normalize = true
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
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 240u);

        Scene scene;
        REQUIRE(scene.load(glassUsda.string()));
        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::DirectLighting);
        h.camera.setUp(glm::vec3(0.0f, 1.0f, 0.0f));
        h.camera.setTarget(glm::vec3(0.0f, 0.0f, 0.0f));
        h.camera.setPosition(glm::vec3(0.0f, 1.4f, 4.2f));
        h.activeFovY = 48.0f;
        h.activeNear = 0.05f;
        h.activeFar = 100.0f;
        h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);

        h.renderFrames(8, 0.0f);

        uint32_t w = 0, hgt = 0;
        std::vector<float> hdrDirect;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrDirect));
        const glm::mat4 vp = h.currentViewProj(w, hgt);
        const ImageStats underGlass = sampleWorldROI(hdrDirect, w, hgt, vp, glm::vec3(-1.8f, 0.0f, 0.0f), 10);
        const ImageStats underOpaque = sampleWorldROI(hdrDirect, w, hgt, vp, glm::vec3(1.8f, 0.0f, 0.0f), 10);

        SPDLOG_INFO("Glass RT Shadow Test: underGlass lum={:.3f} vs underOpaque lum={:.4f}", underGlass.meanLuminance,
                    underOpaque.meanLuminance);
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
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 240u);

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
        h.activeFar = 100.0f;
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
        bool inputs:normalize = true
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
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 240u);

        Scene scene;
        usd_vk::SceneLoadOptions opts{};
        opts.initialTimeCode = 1.0;
        REQUIRE(scene.load(geoUsda.string(), opts));
        REQUIRE(!scene.getDynamicPrototypeIds().empty());

        const uint64_t geomRev0 = scene.getGeometryRevision();
        const uint64_t dynRev0 = scene.getDynamicVertexRevision();

        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::Albedo);
        h.camera.setUp(glm::vec3(0.0f, 1.0f, 0.0f));
        h.camera.setTarget(glm::vec3(0.0f, 0.0f, 0.0f));
        h.camera.setPosition(glm::vec3(0.0f, 0.0f, 5.0f));
        h.activeFovY = 45.0f;
        h.activeNear = 0.05f;
        h.activeFar = 100.0f;
        h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);

        h.renderFrames(3, 0.0f);

        uint32_t w = 0, hgt = 0;
        std::vector<float> albF1;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, albF1));
        const glm::mat4 vp = h.currentViewProj(w, hgt);
        const ImageStats leftF1 = sampleWorldROI(albF1, w, hgt, vp, glm::vec3(-1.2f, 0.0f, 0.0f), 8);
        const ImageStats rightF1 = sampleWorldROI(albF1, w, hgt, vp, glm::vec3(1.2f, 0.0f, 0.0f), 8);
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
        const ImageStats leftF5 = sampleWorldROI(albF5, w, hgt, vp, glm::vec3(-1.2f, 0.0f, 0.0f), 8);
        const ImageStats rightF5 = sampleWorldROI(albF5, w, hgt, vp, glm::vec3(1.2f, 0.0f, 0.0f), 8);
        SPDLOG_INFO("Dynamic Geocache Refit: F1(L={:.2f},R={:.2f}) -> F5(L={:.2f},R={:.2f})", leftF1.mean.g,
                    rightF1.mean.g, leftF5.mean.g, rightF5.mean.g);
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
            std::vector<float> pR(16, 0.92f), pG(16, 0.76f), pB(16, 0.42f);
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
            if (err)
                FreeEXRErrorMessage(err);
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
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 240u);

        Scene scene;
        REQUIRE(scene.load(vcolUsda.string()));
        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::Albedo);
        h.camera.setUp(glm::vec3(0.0f, 1.0f, 0.0f));
        h.camera.setTarget(glm::vec3(0.0f, 0.0f, 0.0f));
        h.camera.setPosition(glm::vec3(0.0f, 0.0f, 4.0f));
        h.activeFovY = 45.0f;
        h.activeNear = 0.05f;
        h.activeFar = 100.0f;
        h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);

        h.renderFrames(3, 0.0f);

        uint32_t w = 0, hgt = 0;
        std::vector<float> alb;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, alb));
        const glm::mat4 vp = h.currentViewProj(w, hgt);
        const ImageStats quad = sampleWorldROI(alb, w, hgt, vp, glm::vec3(0.0f, 0.0f, 0.0f), 12);
        SPDLOG_INFO("Textured Fur displayColor Guard RGB=({:.2f},{:.2f},{:.2f})", quad.mean.r, quad.mean.g,
                    quad.mean.b);
        // Must render warm gold-cream from texture (0.92,0.76,0.42) with R > G > B (catches R/B swap & cyan displayColor multiplication!)
        CHECK(quad.mean.r > 0.80f);
        CHECK(quad.mean.g > 0.65f);
        CHECK(quad.mean.g < 0.85f);
        CHECK(quad.mean.b > 0.30f);
        CHECK(quad.mean.b < 0.55f);
        CHECK(quad.mean.r > quad.mean.g + 0.08f);
        CHECK(quad.mean.g > quad.mean.b + 0.20f);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}

// ============================================================================
// Test 15 [P0]: Zero-Flicker Temporal Stability Test (18 Lights, Native + TAAU 0.67x)
// ============================================================================

TEST_CASE("Lumen GI P0 Regression: Zero-flicker temporal stability on 18-light scene (Native & TAAU 0.67x)",
          "[lumen_gi][stability][flicker][p0]") {
    namespace fs = std::filesystem;
    ScopedTempDir tmpDirGuard("usd_vk_p0_stability");
    const fs::path sceneFile = tmpDirGuard.dir / "multi_light_stability_18.usda";

    {
        std::ofstream ofs(sceneFile);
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
                color3f inputs:diffuseColor = (0.72, 0.70, 0.66)
                float inputs:roughness = 0.75
                token outputs:surface
            }
        }
        def Material "Mat_BackWall" {
            token outputs:surface.connect = </World/Looks/Mat_BackWall/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.65, 0.55, 0.45)
                float inputs:roughness = 0.85
                token outputs:surface
            }
        }
        def Material "Mat_Prop" {
            token outputs:surface.connect = </World/Looks/Mat_Prop/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.78, 0.22, 0.18)
                float inputs:roughness = 0.38
                token outputs:surface
            }
        }
    }
    def Mesh "Floor" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Floor>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-6, 0, -6), (6, 0, -6), (6, 0, 6), (-6, 0, 6)]
        normal3f[] normals = [(0, 1, 0), (0, 1, 0), (0, 1, 0), (0, 1, 0)] (interpolation = "vertex")
    }
    def Mesh "BackWall" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_BackWall>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-6, 0, -4), (6, 0, -4), (6, 5, -4), (-6, 5, -4)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
    def Mesh "CenterBox" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Prop>
        int[] faceVertexCounts = [4,4,4,4,4,4]
        int[] faceVertexIndices = [0,1,2,3, 4,5,6,7, 8,9,10,11, 12,13,14,15, 16,17,18,19, 20,21,22,23]
        point3f[] points = [(-0.7,0,0.7),(0.7,0,0.7),(0.7,1.4,0.7),(-0.7,1.4,0.7),
                            (0.7,0,-0.7),(-0.7,0,-0.7),(-0.7,1.4,-0.7),(0.7,1.4,-0.7),
                            (-0.7,1.4,0.7),(0.7,1.4,0.7),(0.7,1.4,-0.7),(-0.7,1.4,-0.7),
                            (-0.7,0,-0.7),(0.7,0,-0.7),(0.7,0,0.7),(-0.7,0,0.7),
                            (0.7,0,0.7),(0.7,0,-0.7),(0.7,1.4,-0.7),(0.7,1.4,0.7),
                            (-0.7,0,-0.7),(-0.7,0,0.7),(-0.7,1.4,0.7),(-0.7,1.4,-0.7)]
    }
    def DistantLight "KeySun" {
        color3f inputs:color = (1.0, 0.96, 0.88)
        float inputs:intensity = 3.5
        float inputs:angle = 1.2
        bool inputs:normalize = true
        float3 xformOp:rotateXYZ = (-42, 28, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }
    def RectLight "OverheadPanelA" {
        color3f inputs:color = (1.0, 0.95, 0.90)
        float inputs:intensity = 6.0
        float inputs:width = 2.0
        float inputs:height = 1.5
        float3 xformOp:translate = (-1.5, 3.4, 0.0)
        float3 xformOp:rotateXYZ = (-90, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateXYZ"]
    }
    def RectLight "OverheadPanelB" {
        color3f inputs:color = (0.90, 0.95, 1.0)
        float inputs:intensity = 5.0
        float inputs:width = 2.0
        float inputs:height = 1.5
        float3 xformOp:translate = (1.5, 3.4, -0.5)
        float3 xformOp:rotateXYZ = (-90, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateXYZ"]
    }
    def CylinderLight "TubeA" {
        color3f inputs:color = (0.92, 0.97, 1.0)
        float inputs:intensity = 7.0
        float inputs:length = 2.4
        float inputs:radius = 0.08
        float3 xformOp:translate = (0.0, 2.8, -1.8)
        float3 xformOp:rotateXYZ = (90, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateXYZ"]
    }
    def CylinderLight "TubeB" {
        color3f inputs:color = (1.0, 0.92, 0.82)
        float inputs:intensity = 5.5
        float inputs:length = 1.8
        float inputs:radius = 0.08
        float3 xformOp:translate = (-2.4, 2.5, -1.2)
        float3 xformOp:rotateXYZ = (90, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateXYZ"]
    }
)";
        for (int i = 0; i < 13; ++i) {
            const float x = -3.6f + 0.6f * static_cast<float>(i);
            const float z = -2.4f + ((i % 2 == 0) ? 0.4f : -0.4f);
            ofs << "    def SphereLight \"AccentBulb_" << i << "\" {\n"
                << "        float inputs:intensity = 1.2\n"
                << "        float inputs:radius = 0.12\n"
                << "        color3f inputs:color = (" << (0.6f + 0.03f * i) << ", 0.82, " << (1.0f - 0.04f * i) << ")\n"
                << "        float3 xformOp:translate = (" << x << ", 2.1, " << z << ")\n"
                << "        uniform token[] xformOpOrder = [\"xformOp:translate\"]\n"
                << "    }\n";
        }
        ofs << "}\n";
    }

    HeadlessHarness h;
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 640u, 360u);

    Scene scene;
    REQUIRE(scene.load(sceneFile.string()));
    REQUIRE(scene.getLightCount() == 18u);
    h.renderer.setScene(&scene);
    h.renderer.setDebugView(usd_vk::DebugView::Final);
    h.camera.setFromPose(glm::vec3(0.0f, 2.1f, 4.8f), glm::vec3(0.0f, 0.8f, -1.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    h.activeFovY = 48.0f;
    h.activeNear = 0.05f;
    h.activeFar = 100.0f;
    h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);

    auto runStabilityCheck = [&](const char* label, usd_vk::UpscalerConfig upCfg) {
        h.renderer.setUpscalerConfig(upCfg);
        h.renderer.resetTemporalHistory();

        // Converge 24 static frames
        h.renderFrames(24, 0.0f);

        // Capture 5 consecutive frames: f24, f25, f26, f27, f28
        constexpr size_t kFrameCount = 5u;
        std::array<std::vector<uint8_t>, kFrameCount> framesRgba;
        std::array<double, kFrameCount> frameMeanLuma{};
        uint32_t w = 0u, hgt = 0u;

        for (size_t f = 0; f < kFrameCount; ++f) {
            if (f > 0u) {
                h.renderFrames(1, 0.0f);
            }
            REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, framesRgba[f]));
            REQUIRE(w == 640u);
            REQUIRE(hgt == 360u);
            REQUIRE(framesRgba[f].size() == static_cast<size_t>(w) * hgt * 4u);

            double lumaSum = 0.0;
            const size_t pxCount = static_cast<size_t>(w) * hgt;
            for (size_t i = 0; i < pxCount; ++i) {
                const double r = framesRgba[f][i * 4u + 0u] / 255.0;
                const double g = framesRgba[f][i * 4u + 1u] / 255.0;
                const double b = framesRgba[f][i * 4u + 2u] / 255.0;
                lumaSum += 0.2126 * r + 0.7152 * g + 0.0722 * b;
            }
            frameMeanLuma[f] = lumaSum / static_cast<double>(pxCount);
            REQUIRE(frameMeanLuma[f] > 0.10);
        }

        // Verify zero non-finite HDR pixels on final frame
        std::vector<float> hdrFinal;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrFinal));
        const ImageStats hdrStats = analyzeRect(hdrFinal, w, hgt, 0, 0, w, hgt);
        REQUIRE(hdrStats.nonFiniteCount == 0u);

        double worstMad = 0.0;
        double worstP99 = 0.0;
        double worstLumaPumpPct = 0.0;

        const size_t pxCount = static_cast<size_t>(w) * hgt;
        std::vector<float> pixelDiffs;
        pixelDiffs.reserve(pxCount);

        for (size_t f = 1; f < kFrameCount; ++f) {
            pixelDiffs.clear();
            double diffSum = 0.0;
            for (size_t i = 0; i < pxCount; ++i) {
                const float dr =
                    std::abs(int(framesRgba[f][i * 4u + 0u]) - int(framesRgba[f - 1][i * 4u + 0u])) / 255.0f;
                const float dg =
                    std::abs(int(framesRgba[f][i * 4u + 1u]) - int(framesRgba[f - 1][i * 4u + 1u])) / 255.0f;
                const float db =
                    std::abs(int(framesRgba[f][i * 4u + 2u]) - int(framesRgba[f - 1][i * 4u + 2u])) / 255.0f;
                const float avgRgb = (dr + dg + db) / 3.0f;
                diffSum += avgRgb;
                pixelDiffs.push_back(std::max({dr, dg, db}));
            }
            const double mad = diffSum / static_cast<double>(pxCount);
            const size_t p99Idx = (pixelDiffs.size() * 99u) / 100u;
            std::nth_element(pixelDiffs.begin(), pixelDiffs.begin() + static_cast<std::ptrdiff_t>(p99Idx),
                             pixelDiffs.end());
            const double p99 = pixelDiffs[p99Idx];
            const double lumaPumpPct =
                (std::abs(frameMeanLuma[f] - frameMeanLuma[f - 1]) / std::max(frameMeanLuma[f - 1], 1e-4)) * 100.0;

            worstMad = std::max(worstMad, mad);
            worstP99 = std::max(worstP99, p99);
            worstLumaPumpPct = std::max(worstLumaPumpPct, lumaPumpPct);
        }

        SPDLOG_INFO("P0 Temporal Stability [{}] (f24..f28, 18 lights): worstMAD={:.5f} (<0.01), worstP99={:.4f} "
                    "(<0.06), worstLumaPump={:.3f}% (<1.5%)",
                    label, worstMad, worstP99, worstLumaPumpPct);
        REQUIRE(worstMad < 0.01);
        REQUIRE(worstP99 < 0.06);
        REQUIRE(worstLumaPumpPct < 1.5);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    };

    runStabilityCheck("Native", usd_vk::UpscalerConfig{usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true});
    runStabilityCheck("TAAU 0.67x", usd_vk::UpscalerConfig{usd_vk::UpscalerBackend::BuiltinTAAU, 0.67f, 0.25f, true});
}

// ============================================================================
// Test 16 [P0]: Multi-Wall Refractive Glass + Emissive-Behind-Glass + Translucent Backlit Skylight
// ============================================================================

TEST_CASE("Lumen GI P0 Regression: 2-wall refractive glass + emissive-behind-glass & backlit translucent skylight",
          "[lumen_gi][glass][skylight][p0]") {
    namespace fs = std::filesystem;
    ScopedTempDir tmpDirGuard("usd_vk_p0_glass_skylight");

    // --- Part A: 2-Wall Hollow Dielectric Glass Box in front of Bright Emissive Panel + Warm Backdrop ---
    {
        const fs::path multiWallUsda = tmpDirGuard.dir / "two_wall_glass_emissive.usda";
        {
            std::ofstream ofs(multiWallUsda);
            ofs << R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_ClearGlass" {
            token outputs:surface.connect = </World/Looks/Mat_ClearGlass/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.96, 0.99, 1.0)
                float inputs:roughness = 0.04
                float inputs:metallic = 0.0
                float inputs:ior = 1.5
                float inputs:opacity = 0.05
                float inputs:opacityThreshold = 0.0
                token outputs:surface
            }
        }
        def Material "Mat_GreenEmissive" {
            token outputs:surface.connect = </World/Looks/Mat_GreenEmissive/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.05, 0.15, 0.05)
                color3f inputs:emissiveColor = (0.15, 3.0, 0.15)
                float inputs:roughness = 0.5
                token outputs:surface
            }
        }
        def Material "Mat_WarmBackdrop" {
            token outputs:surface.connect = </World/Looks/Mat_WarmBackdrop/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.92, 0.35, 0.08)
                float inputs:roughness = 0.8
                token outputs:surface
            }
        }
    }
    def DistantLight "KeySun" {
        color3f inputs:color = (1.0, 0.97, 0.92)
        float inputs:intensity = 4.5
        float inputs:angle = 1.0
        bool inputs:normalize = true
        float3 xformOp:rotateXYZ = (-25, 20, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }
    def DomeLight "SkyDome" {
        color3f inputs:color = (0.65, 0.78, 0.95)
        float inputs:intensity = 1.2
    }
    def Mesh "WarmBackdrop" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_WarmBackdrop>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-3.0, -2.0, -2.0), (3.0, -2.0, -2.0), (3.0, 2.5, -2.0), (-3.0, 2.5, -2.0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
    def Mesh "EmissivePanel" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_GreenEmissive>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1.5, 0.25, -1.6), (1.7, 0.25, -1.6), (1.7, 1.05, -1.6), (-1.5, 1.05, -1.6)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
    def Mesh "GlassBoxFrontWall" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_ClearGlass>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1.7, -1.2, 0.35), (0.0, -1.2, 0.35), (0.0, 1.4, 0.35), (-1.7, 1.4, 0.35)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
    def Mesh "GlassBoxBackWall" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_ClearGlass>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1.7, -1.2, -0.35), (0.0, -1.2, -0.35), (0.0, 1.4, -0.35), (-1.7, 1.4, -0.35)]
        normal3f[] normals = [(0, 0, -1), (0, 0, -1), (0, 0, -1), (0, 0, -1)] (interpolation = "vertex")
    }
    def Mesh "GrazingGlassPane" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_ClearGlass>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-2.3, -1.0, 0.9), (-1.85, -1.0, -0.9), (-1.85, 1.2, -0.9), (-2.3, 1.2, 0.9)]
        normal3f[] normals = [(0.97, 0, 0.24), (0.97, 0, 0.24), (0.97, 0, 0.24), (0.97, 0, 0.24)] (interpolation = "vertex")
    }
}
)";
        }

        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 640u, 360u);
        REQUIRE(h.renderer.isRayTracingActive());

        Scene scene;
        REQUIRE(scene.load(multiWallUsda.string()));
        const usd_vk::UsdMaterialData* glassMat = scene.findMaterialByPath("/World/Looks/Mat_ClearGlass");
        REQUIRE(glassMat != nullptr);
        REQUIRE(glassMat->isDielectricGlass);
        REQUIRE_FALSE(glassMat->geometryThinWalled);

        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::Final);
        h.camera.setFromPose(glm::vec3(0.0f, 0.2f, 4.2f), glm::vec3(0.0f, 0.1f, -1.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        h.activeFovY = 48.0f;
        h.activeNear = 0.05f;
        h.activeFar = 100.0f;
        h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);

        h.renderFrames(16, 0.0f);

        uint32_t w = 0u, hgt = 0u;
        std::vector<float> hdr;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdr));
        const ImageStats full = analyzeRect(hdr, w, hgt, 0, 0, w, hgt);
        REQUIRE(full.nonFiniteCount == 0u);

        const glm::mat4 vp = h.currentViewProj(w, hgt);
        const ImageStats emissiveGlass = sampleWorldROI(hdr, w, hgt, vp, glm::vec3(-0.85f, 0.65f, -1.6f), 10);
        const ImageStats emissiveRef = sampleWorldROI(hdr, w, hgt, vp, glm::vec3(0.85f, 0.65f, -1.6f), 10);
        const ImageStats backdropGlass = sampleWorldROI(hdr, w, hgt, vp, glm::vec3(-0.85f, -0.45f, -2.0f), 12);
        const ImageStats backdropRef = sampleWorldROI(hdr, w, hgt, vp, glm::vec3(0.85f, -0.45f, -2.0f), 12);
        const ImageStats grazingPane = sampleWorldROI(hdr, w, hgt, vp, glm::vec3(-2.05f, 0.10f, 0.0f), 6);

        SPDLOG_INFO("2-Wall Refractive Glass: emissiveGlass=({:.2f},{:.2f},{:.2f}) ref=({:.2f},{:.2f},{:.2f}) | "
                    "backdropGlass=({:.2f},{:.2f},{:.2f}) ref=({:.2f},{:.2f},{:.2f}) | grazingLum={:.3f}",
                    emissiveGlass.mean.r, emissiveGlass.mean.g, emissiveGlass.mean.b, emissiveRef.mean.r,
                    emissiveRef.mean.g, emissiveRef.mean.b, backdropGlass.mean.r, backdropGlass.mean.g,
                    backdropGlass.mean.b, backdropRef.mean.r, backdropRef.mean.g, backdropRef.mean.b,
                    grazingPane.meanLuminance);

        REQUIRE(emissiveGlass.mean.g > 0.80f);
        REQUIRE(emissiveGlass.mean.g > emissiveGlass.mean.r * 2.0f);
        REQUIRE(emissiveGlass.mean.g > emissiveRef.mean.g * 0.45f);

        REQUIRE(backdropGlass.mean.r > backdropGlass.mean.b * 1.4f);
        REQUIRE(backdropGlass.meanLuminance > backdropRef.meanLuminance * 0.40f);
        REQUIRE(backdropGlass.meanLuminance > 0.15f);

        REQUIRE(grazingPane.nonFiniteCount == 0u);
        REQUIRE(grazingPane.meanLuminance > 0.10f);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }

    // --- Part B: Backlit Translucent Skylight Panel vs Opaque Roof Beam under Overhead Sun ---
    {
        const fs::path skylightUsda = tmpDirGuard.dir / "backlit_translucent_skylight.usda";
        {
            std::ofstream ofs(skylightUsda);
            ofs << R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_Skylight" {
            token outputs:surface.connect = </World/Looks/Mat_Skylight/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.95, 0.90, 0.80)
                float inputs:roughness = 0.45
                float inputs:metallic = 0.0
                float inputs:ior = 1.48
                float inputs:opacity = 0.72
                token outputs:surface
            }
        }
        def Material "Mat_OpaqueRoof" {
            token outputs:surface.connect = </World/Looks/Mat_OpaqueRoof/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.18, 0.18, 0.18)
                float inputs:roughness = 0.85
                token outputs:surface
            }
        }
        def Material "Mat_Floor" {
            token outputs:surface.connect = </World/Looks/Mat_Floor/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.80, 0.80, 0.80)
                float inputs:roughness = 0.80
                token outputs:surface
            }
        }
    }
    def DistantLight "OverheadSun" {
        color3f inputs:color = (1.0, 0.95, 0.84)
        float inputs:intensity = 12.0
        float inputs:angle = 1.0
        bool inputs:normalize = true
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
    def Mesh "SkylightPanel" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Skylight>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-4.5, 3.0, 4.5), (-0.1, 3.0, 4.5), (-0.1, 3.0, -4.5), (-4.5, 3.0, -4.5)]
        normal3f[] normals = [(0, -1, 0), (0, -1, 0), (0, -1, 0), (0, -1, 0)] (interpolation = "vertex")
    }
    def Mesh "OpaqueRoof" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_OpaqueRoof>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(0.1, 3.0, 4.5), (4.5, 3.0, 4.5), (4.5, 3.0, -4.5), (0.1, 3.0, -4.5)]
        normal3f[] normals = [(0, -1, 0), (0, -1, 0), (0, -1, 0), (0, -1, 0)] (interpolation = "vertex")
    }
}
)";
        }

        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 480u, 320u);

        Scene scene;
        REQUIRE(scene.load(skylightUsda.string()));
        const usd_vk::UsdMaterialData* skyMat = scene.findMaterialByPath("/World/Looks/Mat_Skylight");
        REQUIRE(skyMat != nullptr);
        REQUIRE(skyMat->isBacklitTranslucent);
        REQUIRE(skyMat->geometryThinWalled);

        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::Final);

        h.camera.setFromPose(glm::vec3(0.0f, 1.0f, 3.2f), glm::vec3(0.0f, 3.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        h.activeFovY = 55.0f;
        h.activeNear = 0.05f;
        h.activeFar = 100.0f;
        h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);
        h.renderFrames(12, 0.0f);

        uint32_t w = 0u, hgt = 0u;
        std::vector<float> hdrUp;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrUp));
        const glm::mat4 vpUp = h.currentViewProj(w, hgt);
        const ImageStats skyROI = sampleWorldROI(hdrUp, w, hgt, vpUp, glm::vec3(-1.6f, 3.0f, 0.0f), 10);
        const ImageStats roofROI = sampleWorldROI(hdrUp, w, hgt, vpUp, glm::vec3(1.6f, 3.0f, 0.0f), 10);
        SPDLOG_INFO("Backlit Skylight Ceiling View: skylightLum={:.3f} vs opaqueRoofLum={:.4f}", skyROI.meanLuminance,
                    roofROI.meanLuminance);
        REQUIRE(skyROI.nonFiniteCount == 0u);
        REQUIRE(roofROI.nonFiniteCount == 0u);
        REQUIRE(skyROI.meanLuminance > 0.25f);
        REQUIRE(skyROI.meanLuminance > roofROI.meanLuminance * 2.5f);

        h.camera.setFromPose(glm::vec3(0.0f, 1.8f, 3.8f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        h.renderer.resetTemporalHistory();
        h.renderFrames(12, 0.0f);

        std::vector<float> hdrFloor;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrFloor));
        const glm::mat4 vpFloor = h.currentViewProj(w, hgt);
        const ImageStats floorUnderSky = sampleWorldROI(hdrFloor, w, hgt, vpFloor, glm::vec3(-1.8f, 0.0f, 0.0f), 10);
        const ImageStats floorUnderRoof = sampleWorldROI(hdrFloor, w, hgt, vpFloor, glm::vec3(1.8f, 0.0f, 0.0f), 10);
        SPDLOG_INFO("Backlit Skylight Floor View: underSkylightLum={:.3f} vs underOpaqueRoofLum={:.4f}",
                    floorUnderSky.meanLuminance, floorUnderRoof.meanLuminance);
        REQUIRE(floorUnderSky.nonFiniteCount == 0u);
        REQUIRE(floorUnderRoof.nonFiniteCount == 0u);
        REQUIRE(floorUnderSky.meanLuminance > 0.40f);
        REQUIRE(floorUnderSky.meanLuminance > floorUnderRoof.meanLuminance * 3.0f);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}

// ============================================================================
// Test 18 [P0]: BasisCurves Fur Tuft Ribbon Handedness, Temporal Stability & Dynamic Motion Vectors
// ============================================================================

TEST_CASE("Lumen GI P0 Regression: BasisCurves fur tuft ribbon handedness, temporal stability & dynamic motion vectors",
          "[lumen_gi][curves][fur][stability][p0]") {
    namespace fs = std::filesystem;
    ScopedTempDir tmpDirGuard("usd_vk_p0_basis_curves_fur");
    const fs::path sceneFile = tmpDirGuard.dir / "basis_curves_fur_tuft.usda";

    // Author a real OpenUSD BasisCurves dense fur-tuft + glossy floor + backdrop scene
    // with animated points across frames 1..3 (constant topology, identity xform) and static hold.
    {
        std::ofstream ofs(sceneFile);
        ofs << R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
    startTimeCode = 1
    endTimeCode = 3
    timeCodesPerSecond = 24
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_Fur" {
            token outputs:surface.connect = </World/Looks/Mat_Fur/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.76, 0.56, 0.36)
                float inputs:roughness = 0.78
                float inputs:metallic = 0.0
                token outputs:surface
            }
        }
        def Material "Mat_GlossyFloor" {
            token outputs:surface.connect = </World/Looks/Mat_GlossyFloor/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.34, 0.25, 0.18)
                float inputs:roughness = 0.18
                float inputs:metallic = 0.0
                token outputs:surface
            }
        }
        def Material "Mat_Backdrop" {
            token outputs:surface.connect = </World/Looks/Mat_Backdrop/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.55, 0.52, 0.48)
                float inputs:roughness = 0.85
                token outputs:surface
            }
        }
    }
    def DistantLight "KeySun" {
        color3f inputs:color = (1.0, 0.96, 0.88)
        float inputs:intensity = 3.2
        float inputs:angle = 1.2
        bool inputs:normalize = true
        float3 xformOp:rotateXYZ = (-42, 26, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }
    def RectLight "FillPanel" {
        color3f inputs:color = (0.90, 0.95, 1.0)
        float inputs:intensity = 5.0
        float inputs:width = 1.8
        float inputs:height = 1.4
        float3 xformOp:translate = (-1.6, 2.4, 1.2)
        float3 xformOp:rotateXYZ = (-55, -32, 0)
        uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateXYZ"]
    }
    def SphereLight "RimBulb" {
        color3f inputs:color = (1.0, 0.90, 0.78)
        float inputs:intensity = 2.4
        float inputs:radius = 0.14
        float3 xformOp:translate = (1.5, 1.7, -0.8)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
    def Mesh "GlossyFloor" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_GlossyFloor>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-4.0, 0.0, -4.0), (4.0, 0.0, -4.0), (4.0, 0.0, 4.0), (-4.0, 0.0, 4.0)]
        normal3f[] normals = [(0, 1, 0), (0, 1, 0), (0, 1, 0), (0, 1, 0)] (interpolation = "vertex")
    }
    def Mesh "BackdropWall" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Backdrop>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-4.0, 0.0, -2.2), (4.0, 0.0, -2.2), (4.0, 3.8, -2.2), (-4.0, 3.8, -2.2)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
    def BasisCurves "FurTuft" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Fur>
        uniform token type = "cubic"
        uniform token basis = "bspline"
        uniform token wrap = "pinned"
)";
        constexpr int kGridX = 12;
        constexpr int kGridZ = 12;
        constexpr int kStrandCount = kGridX * kGridZ;

        ofs << "        int[] curveVertexCounts = [";
        for (int s = 0; s < kStrandCount; ++s) {
            if (s > 0)
                ofs << ", ";
            ofs << "4";
        }
        ofs << "]\n";

        ofs << "        float[] widths = [";
        for (int s = 0; s < kStrandCount; ++s) {
            if (s > 0)
                ofs << ", ";
            ofs << "0.024, 0.020, 0.014, 0.008";
        }
        ofs << "] (interpolation = \"vertex\")\n";

        ofs << "        point3f[] points.timeSamples = {\n";
        for (int frame = 1; frame <= 3; ++frame) {
            const float swayX = 0.16f * static_cast<float>(frame - 1);
            const float dropY = 0.025f * static_cast<float>(frame - 1);
            ofs << "            " << frame << ": [";
            bool firstPt = true;
            for (int iz = 0; iz < kGridZ; ++iz) {
                for (int ix = 0; ix < kGridX; ++ix) {
                    const float u = (static_cast<float>(ix) / static_cast<float>(kGridX - 1)) * 2.0f - 1.0f;
                    const float v = (static_cast<float>(iz) / static_cast<float>(kGridZ - 1)) * 2.0f - 1.0f;
                    const float rx = u * 0.48f;
                    const float rz = v * 0.30f;
                    const float archX = 0.08f * std::sin(u * 2.1f + v * 1.3f);
                    const float archZ = 0.06f * std::cos(u * 1.7f - v * 2.0f);
                    const float hScale = 0.72f + 0.14f * (1.0f - 0.4f * (u * u + v * v));

                    const std::array<glm::vec3, 4> pts = {
                        glm::vec3(rx, 0.03f, rz),
                        glm::vec3(rx + archX * 0.35f + swayX * 0.30f, 0.03f + hScale * 0.36f - dropY * 0.25f,
                                  rz + archZ * 0.35f),
                        glm::vec3(rx + archX * 0.80f + swayX * 0.75f, 0.03f + hScale * 0.72f - dropY * 0.70f,
                                  rz + archZ * 0.75f),
                        glm::vec3(rx + archX * 1.15f + swayX * 1.15f, 0.03f + hScale * 1.00f - dropY * 1.00f,
                                  rz + archZ * 1.10f)};
                    for (const glm::vec3& p : pts) {
                        if (!firstPt)
                            ofs << ", ";
                        firstPt = false;
                        ofs << "(" << p.x << ", " << p.y << ", " << p.z << ")";
                    }
                }
            }
            ofs << "]";
            if (frame < 3)
                ofs << ",";
            ofs << "\n";
        }
        ofs << "        }\n";
        ofs << "    }\n}\n";
    }

    // --- Part (a): Verify OpenUSD BasisCurves provenance, signed ±radius half-widths & ribbon handedness ---
    usd_vk::SceneLoadOptions loadOpts{};
    loadOpts.curveMode = usd_vk::CurveTessellationMode::Ribbon;
    loadOpts.initialTimeCode = 1.0;

    Scene scene;
    REQUIRE(scene.load(sceneFile.string(), loadOpts));
    REQUIRE(scene.getPrototypeCount() >= 3u);

    const usd_vk::MeshData* furMesh = scene.findMeshByPath("/World/FurTuft");
    REQUIRE(furMesh != nullptr);
    REQUIRE(furMesh->isBasisCurves);
    REQUIRE(furMesh->isDynamicGeometry);
    REQUIRE(furMesh->prototypeId >= 0);

    const usd_vk::Mesh& furProto = scene.getPrototypes()[static_cast<size_t>(furMesh->prototypeId)];
    REQUIRE(furProto.isBasisCurves());
    REQUIRE(furProto.isDynamicGeometry());

    const auto& verts = furProto.getVertices();
    const auto& normals = furProto.getNormals();
    const auto& tangents = furProto.getTangents();
    const auto& halfWidths = furProto.getCurveHalfWidths();

    REQUIRE(verts.size() >= 144u * 4u);
    REQUIRE(verts.size() % 2u == 0u);
    REQUIRE(normals.size() == verts.size());
    REQUIRE(tangents.size() == verts.size());
    REQUIRE(halfWidths.size() == verts.size());

    uint32_t pairChecks = 0u;
    for (size_t v = 0; v + 1u < verts.size(); v += 2u) {
        const float wL = halfWidths[v + 0u];
        const float wR = halfWidths[v + 1u];
        REQUIRE(std::isfinite(wL));
        REQUIRE(std::isfinite(wR));
        REQUIRE(wL < -1e-4f);
        REQUIRE(wR > 1e-4f);
        REQUIRE(std::abs(wL + wR) < 1e-5f);

        const glm::vec3 nL = glm::normalize(normals[v + 0u]);
        const glm::vec3 tL = glm::normalize(glm::vec3(tangents[v + 0u]));
        const glm::vec3 nR = glm::normalize(normals[v + 1u]);
        const glm::vec3 tR = glm::normalize(glm::vec3(tangents[v + 1u]));

        const glm::vec3 sideFromCrossL = glm::cross(nL, tL);
        const glm::vec3 sideFromCrossR = glm::cross(nR, tR);
        const glm::vec3 geomSpan = verts[v + 1u] - verts[v + 0u];
        const float spanLen = glm::length(geomSpan);
        REQUIRE(spanLen > 1e-4f);
        const glm::vec3 geomSide = geomSpan / spanLen;

        // Locked contract: cross(faceNormal, tangent) == +sideAxis
        REQUIRE(glm::dot(sideFromCrossL, geomSide) > 0.999f);
        REQUIRE(glm::dot(sideFromCrossR, geomSide) > 0.999f);

        // Centerline reconstruction from both ribbon edges must converge to the exact same centerline
        const glm::vec3 centerL = verts[v + 0u] - sideFromCrossL * wL;
        const glm::vec3 centerR = verts[v + 1u] - sideFromCrossR * wR;
        REQUIRE(glm::length(centerL - centerR) < 1e-4f);
        ++pairChecks;
    }
    REQUIRE(pairChecks == verts.size() / 2u);

    // Non-curve meshes must NOT be tagged as BasisCurves and must have empty curveHalfWidths
    const usd_vk::MeshData* floorMesh = scene.findMeshByPath("/World/GlossyFloor");
    REQUIRE(floorMesh != nullptr);
    REQUIRE_FALSE(floorMesh->isBasisCurves);
    REQUIRE(floorMesh->prototypeId >= 0);
    const usd_vk::Mesh& floorProto = scene.getPrototypes()[static_cast<size_t>(floorMesh->prototypeId)];
    REQUIRE_FALSE(floorProto.isBasisCurves());
    REQUIRE(floorProto.getCurveHalfWidths().empty());

    // Verify SceneInstance provenance flag propagation
    bool foundFurInst = false;
    for (const auto& inst : scene.getInstances()) {
        if (inst.prototypeId == furMesh->prototypeId) {
            REQUIRE(inst.isBasisCurves);
            foundFurInst = true;
        } else {
            REQUIRE_FALSE(inst.isBasisCurves);
        }
    }
    REQUIRE(foundFurInst);

    // --- Part (b): Real Vulkan LumenGIPipeline Native & TAAU 0.67x converged stability (validation=ON) ---
    HeadlessHarness h;
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 640u, 360u);

    h.renderer.setScene(&scene);
    h.renderer.setDebugView(usd_vk::DebugView::Final);
    h.camera.setFromPose(glm::vec3(0.0f, 0.85f, 2.30f), glm::vec3(0.0f, 0.42f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    h.activeFovY = 45.0f;
    h.activeNear = 0.05f;
    h.activeFar = 100.0f;
    h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);

    auto computeRectMadRGBA8 = [](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, uint32_t width,
                                  uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) -> double {
        if (x1 <= x0 || y1 <= y0)
            return 0.0;
        double sum = 0.0;
        uint64_t count = 0u;
        for (uint32_t y = y0; y < y1; ++y) {
            for (uint32_t x = x0; x < x1; ++x) {
                const size_t idx = (static_cast<size_t>(y) * width + x) * 4u;
                const double dr = std::abs(int(a[idx + 0u]) - int(b[idx + 0u])) / 255.0;
                const double dg = std::abs(int(a[idx + 1u]) - int(b[idx + 1u])) / 255.0;
                const double db = std::abs(int(a[idx + 2u]) - int(b[idx + 2u])) / 255.0;
                sum += (dr + dg + db) / 3.0;
                ++count;
            }
        }
        return (count > 0u) ? (sum / static_cast<double>(count)) : 0.0;
    };

    auto runCurveStability = [&](const char* label, usd_vk::UpscalerConfig upCfg) {
        h.renderer.setUpscalerConfig(upCfg);
        h.renderer.setDebugView(usd_vk::DebugView::Final);
        h.renderer.resetTemporalHistory();

        // Converge 20 static frames at timeCode 1.0
        h.renderFrames(20, 0.0f);

        constexpr size_t kFrameCount = 4u;
        std::array<std::vector<uint8_t>, kFrameCount> framesRgba;
        uint32_t w = 0u, hgt = 0u;
        for (size_t f = 0; f < kFrameCount; ++f) {
            if (f > 0u) {
                h.renderFrames(1, 0.0f);
            }
            REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, framesRgba[f]));
            REQUIRE(w == 640u);
            REQUIRE(hgt == 360u);
        }

        // Verify HDR frame is finite and fur tuft + glossy floor are visibly rendered
        std::vector<float> hdr;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdr));
        const ImageStats fullHdr = analyzeRect(hdr, w, hgt, 0, 0, w, hgt);
        REQUIRE(fullHdr.nonFiniteCount == 0u);

        const glm::mat4 vp = h.currentViewProj(w, hgt);
        int tuftCx = 0, tuftCy = 0;
        REQUIRE(projectWorldToPixel(vp, glm::vec3(0.0f, 0.42f, 0.0f), w, hgt, tuftCx, tuftCy));
        const uint32_t tx0 = static_cast<uint32_t>(std::max(0, tuftCx - 64));
        const uint32_t ty0 = static_cast<uint32_t>(std::max(0, tuftCy - 48));
        const uint32_t tx1 = static_cast<uint32_t>(std::min(static_cast<int>(w), tuftCx + 64));
        const uint32_t ty1 = static_cast<uint32_t>(std::min(static_cast<int>(hgt), tuftCy + 48));

        const ImageStats tuftHdr = analyzeRect(hdr, w, hgt, tx0, ty0, tx1, ty1);
        REQUIRE(tuftHdr.nonFiniteCount == 0u);
        REQUIRE(tuftHdr.meanLuminance > 0.05f);

        int floorCx = 0, floorCy = 0;
        REQUIRE(projectWorldToPixel(vp, glm::vec3(0.0f, 0.0f, 0.55f), w, hgt, floorCx, floorCy));
        const uint32_t fx0 = static_cast<uint32_t>(std::max(0, floorCx - 60));
        const uint32_t fy0 = static_cast<uint32_t>(std::max(0, floorCy - 20));
        const uint32_t fx1 = static_cast<uint32_t>(std::min(static_cast<int>(w), floorCx + 60));
        const uint32_t fy1 = static_cast<uint32_t>(std::min(static_cast<int>(hgt), floorCy + 20));

        double worstTuftMad = 0.0;
        double worstFloorMad = 0.0;
        double worstFullMad = 0.0;
        for (size_t f = 1; f < kFrameCount; ++f) {
            worstTuftMad =
                std::max(worstTuftMad, computeRectMadRGBA8(framesRgba[f], framesRgba[f - 1], w, tx0, ty0, tx1, ty1));
            worstFloorMad =
                std::max(worstFloorMad, computeRectMadRGBA8(framesRgba[f], framesRgba[f - 1], w, fx0, fy0, fx1, fy1));
            worstFullMad =
                std::max(worstFullMad, computeRectMadRGBA8(framesRgba[f], framesRgba[f - 1], w, 0, 0, w, hgt));
        }

        SPDLOG_INFO("BasisCurves Fur Stability [{}] (f20..f23): tuftMAD={:.5f} ({:.2f}/255), floorMAD={:.5f} "
                    "({:.2f}/255), fullMAD={:.5f} ({:.2f}/255)",
                    label, worstTuftMad, worstTuftMad * 255.0, worstFloorMad, worstFloorMad * 255.0, worstFullMad,
                    worstFullMad * 255.0);
        REQUIRE(worstTuftMad < 0.015);
        REQUIRE(worstFloorMad < 0.012);
        REQUIRE(worstFullMad < 0.010);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    };

    runCurveStability("Native", usd_vk::UpscalerConfig{usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true});
    runCurveStability("TAAU 0.67x", usd_vk::UpscalerConfig{usd_vk::UpscalerBackend::BuiltinTAAU, 0.67f, 0.25f, true});

    // --- Part (c): Animated per-vertex motion vectors (m_prevDynamicPosBuffer BDA) & pause catch-up guard ---
    h.renderer.setUpscalerConfig(usd_vk::UpscalerConfig{usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true});
    h.renderer.setDebugView(usd_vk::DebugView::MotionVectors);
    h.renderFrames(2, 0.0f);

    uint32_t w = 0u, hgt = 0u;
    std::vector<float> motStatic;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, motStatic));
    const glm::mat4 vp = h.currentViewProj(w, hgt);

    // Static hold at frame 1 must have zero motion on both curve tuft and backdrop
    const ImageStats tuftStaticMot = sampleWorldROI(motStatic, w, hgt, vp, glm::vec3(0.0f, 0.45f, 0.0f), 40);
    REQUIRE(tuftStaticMot.nonFiniteCount == 0u);
    REQUIRE(tuftStaticMot.maxVal.r < 1e-3f);
    REQUIRE(tuftStaticMot.maxVal.g < 1e-3f);

    // Advance 1 animated timeCode (1.0 -> 2.0): must update in-place via dynamicVertexRevision without structural rebuild
    const uint64_t geomRevBefore = scene.getGeometryRevision();
    const uint64_t dynRevBefore = scene.getDynamicVertexRevision();
    REQUIRE(scene.setTimeCode(2.0));
    REQUIRE(scene.getGeometryRevision() == geomRevBefore);
    REQUIRE(scene.getDynamicVertexRevision() > dynRevBefore);

    // Render 1 frame to exercise m_prevDynamicPosBuffer BDA per-vertex motion vectors in gbuffer.vert
    h.renderFrames(1, 1.0f / 24.0f);
    std::vector<float> motAnim;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, motAnim));

    // DebugView::MotionVectors outputs vec3(abs(motGeo.xy) * 20.0, 0.0)
    const ImageStats tuftAnimMot = sampleWorldROI(motAnim, w, hgt, vp, glm::vec3(0.10f, 0.48f, 0.0f), 48);
    const ImageStats backdropAnimMot = sampleWorldROI(motAnim, w, hgt, vp, glm::vec3(-1.45f, 1.35f, -2.2f), 20);
    SPDLOG_INFO("BasisCurves Per-Vertex Motion (t=1->2): tuftMean=({:.4f},{:.4f}) tuftMax=({:.4f},{:.4f}) | "
                "backdropMax=({:.5f},{:.5f})",
                tuftAnimMot.mean.r, tuftAnimMot.mean.g, tuftAnimMot.maxVal.r, tuftAnimMot.maxVal.g,
                backdropAnimMot.maxVal.r, backdropAnimMot.maxVal.g);
    REQUIRE(tuftAnimMot.nonFiniteCount == 0u);
    REQUIRE(tuftAnimMot.mean.r > 0.05f);
    REQUIRE(tuftAnimMot.maxVal.r > 0.20f);
    REQUIRE(backdropAnimMot.maxVal.r < 1e-3f);
    REQUIRE(backdropAnimMot.maxVal.g < 1e-3f);
    REQUIRE(h.context.getValidationErrorCount() == 0u);

    // Render 2 paused frames (unchanged timeCode 2.0) to exercise the pause catch-up guard (prevVertMeta.xy -> 0)
    REQUIRE_FALSE(scene.setTimeCode(2.0));
    h.renderFrames(1, 1.0f / 24.0f);
    std::vector<float> motPaused1;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, motPaused1));
    const ImageStats tuftPaused1 = sampleWorldROI(motPaused1, w, hgt, vp, glm::vec3(0.10f, 0.48f, 0.0f), 48);
    REQUIRE(tuftPaused1.nonFiniteCount == 0u);
    REQUIRE(tuftPaused1.maxVal.r < 1e-3f);
    REQUIRE(tuftPaused1.maxVal.g < 1e-3f);

    h.renderFrames(1, 1.0f / 24.0f);
    std::vector<float> motPaused2;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, motPaused2));
    const ImageStats tuftPaused2 = sampleWorldROI(motPaused2, w, hgt, vp, glm::vec3(0.10f, 0.48f, 0.0f), 48);
    REQUIRE(tuftPaused2.nonFiniteCount == 0u);
    REQUIRE(tuftPaused2.maxVal.r < 1e-3f);
    REQUIRE(tuftPaused2.maxVal.g < 1e-3f);

    // Advance one more timeCode (2.0 -> 3.0) in Final mode + 2 paused frames and confirm clean shading & shutdown
    h.renderer.setDebugView(usd_vk::DebugView::Final);
    REQUIRE(scene.setTimeCode(3.0));
    REQUIRE(scene.getGeometryRevision() == geomRevBefore);
    h.renderFrames(3, 2.0f / 24.0f);
    std::vector<float> finalHdr;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, finalHdr));
    const ImageStats finalStats = analyzeRect(finalHdr, w, hgt, 0, 0, w, hgt);
    REQUIRE(finalStats.nonFiniteCount == 0u);
    REQUIRE(finalStats.meanLuminance > 0.05f);
    REQUIRE(h.context.getValidationErrorCount() == 0u);
}

TEST_CASE("Wave 3 Hardening: Renderer RAII destructor cleanup & Vulkan 8.2 composite overlay capture",
          "[lumen_gi][renderer][composite][raii][VulkanGPUTests]") {
    // 1. Verify Renderer RAII destructor frees all owned Vulkan handles & VMA buffers without explicit cleanup()
    {
        usd_vk::test::ScopedVulkanTestContext fx(320, 240, /*enableValidation=*/true, "RendererRaiiTest");
        SKIP_IF_NO_DISPLAY(fx);
        REQUIRE(fx.ready());

        const uint64_t vmaBefore = fx.context.getVmaAllocatedBytes();
        {
            usd_vk::LumenGIPipeline giPipeline;
            REQUIRE(giPipeline.initialize(fx.context, fx.context.getSwapchain().getRenderPass(),
                                          fx.context.getSwapchain().getExtent()));
            REQUIRE(fx.context.getVmaAllocatedBytes() > vmaBefore);
            // Intentionally omit giPipeline.cleanup(fx.context) to verify ~LumenGIPipeline() RAII cleanup!
        }
        fx.context.waitIdle();
        REQUIRE(fx.context.getVmaAllocatedBytes() <= vmaBefore);
        REQUIRE(fx.context.getValidationErrorCount() == 0u);

        {
            usd_vk::Renderer renderer;
            REQUIRE(renderer.initialize(fx.context));
            renderer.render(fx.context, 0.0f);
            // Intentionally omit renderer.cleanup(fx.context) to verify ~Renderer() RAII cleanup!
        }
        fx.context.waitIdle();
        const uint64_t vmaAfter = fx.context.getVmaAllocatedBytes();
        REQUIRE(vmaAfter <= vmaBefore);
        REQUIRE(fx.context.getValidationErrorCount() == 0u);
    }

    // 2. Verify Vulkan §8.2 composite capture invokes injected OverlayRenderCallback, outputs valid PNG,
    //    forces alpha == 255, leaves 0 persistent VRAM, and causes 0 validation errors.
    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/true);

        Scene scene;
        REQUIRE(scene.load(scenePath("01_cornell_box_gi.usda").string()));
        h.renderer.setScene(&scene);
        h.camera.setFromPose(glm::vec3(0.0f, 1.0f, 3.2f), glm::vec3(0.0f, 1.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        h.renderer.setCamera(&h.camera);

        uint32_t overlayCalls = 0u;
        h.renderer.setOverlayRenderCallback([&overlayCalls](vk::CommandBuffer cmd) {
            if (cmd) {
                ++overlayCalls;
            }
        });

        h.renderFrames(2, 0.0f);
        REQUIRE(overlayCalls == 2u);

        const uint64_t vmaBeforeCapture = h.context.getVmaAllocatedBytes();
        uint32_t capW = 0u;
        uint32_t capH = 0u;
        std::vector<uint8_t> rgba8;
        REQUIRE(h.renderer.captureCompositeRGBA8(h.context, capW, capH, rgba8));
        REQUIRE(overlayCalls == 3u);
        REQUIRE(capW == h.context.getSwapchain().getExtent().width);
        REQUIRE(capH == h.context.getSwapchain().getExtent().height);
        REQUIRE(rgba8.size() == static_cast<size_t>(capW) * capH * 4u);

        // Verify alpha == 255 everywhere and image is non-black
        uint64_t rgbSum = 0ull;
        for (size_t i = 0; i < static_cast<size_t>(capW) * capH; ++i) {
            REQUIRE(rgba8[i * 4u + 3u] == 255u);
            rgbSum += rgba8[i * 4u + 0u] + rgba8[i * 4u + 1u] + rgba8[i * 4u + 2u];
        }
        REQUIRE(rgbSum > 0ull);

        const std::filesystem::path tmpPng =
            std::filesystem::temp_directory_path() / "usd_vk_composite_capture_test.png";
        std::error_code ec;
        std::filesystem::remove(tmpPng, ec);
        REQUIRE(h.renderer.saveCompositeScreenshotPNG(h.context, tmpPng));
        REQUIRE(std::filesystem::exists(tmpPng, ec));
        REQUIRE(std::filesystem::file_size(tmpPng, ec) > 64u);
        std::filesystem::remove(tmpPng, ec);

        // Confirm zero persistent VRAM retained by temporary composite capture resources
        REQUIRE(h.context.getVmaAllocatedBytes() <= vmaBeforeCapture);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}

// ============================================================================
// Issue #9 Tests: 6-MRT Object/Prim ID, Picking (Native/TAAU/MtlX/PointInstancer/
// Hidden Remap), Bitset Marquee, Glass Depth-Layer Cycling, Wireframe Highlight,
// Post-Tonemap Outline vs Zero HDR Leak, GPU Timestamp Budgets & VMA Leak Safety
// ============================================================================

namespace {

bool projectWorldToNormalizedUV(const glm::mat4& vp, const glm::vec3& worldPos, float& outU, float& outV) {
    const glm::vec4 clip = vp * glm::vec4(worldPos, 1.0f);
    if (clip.w <= 1e-5f) {
        return false;
    }
    const glm::vec3 ndc = glm::vec3(clip) / clip.w;
    if (ndc.z < 0.0f || ndc.z > 1.0f) {
        return false;
    }
    outU = ndc.x * 0.5f + 0.5f;
    outV = ndc.y * 0.5f + 0.5f;
    return outU >= 0.0f && outU <= 1.0f && outV >= 0.0f && outV <= 1.0f;
}

std::optional<uint32_t> findSceneInstanceByPath(const Scene& scene, std::string_view exactPath) {
    const auto& instances = scene.getInstances();
    for (size_t i = 0; i < instances.size(); ++i) {
        if (instances[i].primPath == exactPath) {
            return static_cast<uint32_t>(i);
        }
    }
    return std::nullopt;
}

} // namespace

TEST_CASE("Issue #9 GPU Picking: Native 1.0, TAAU 0.5/0.67, Live MaterialX (Scene 03), Hidden Prim Remapping & "
          "PointInstancer (Scene 04)",
          "[lumen_gi][selection][picking][VulkanGPUTests]") {
    // --- Part A: Cornell Box Picking across Native 1.0, TAAU 0.67, TAAU 0.5, Async Pick & Hidden Prim Remapping ---
    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 640u, 360u);

        Scene scene;
        REQUIRE(scene.load(scenePath("01_cornell_box_gi.usda").string()));
        h.renderer.setScene(&scene);
        h.applySceneCamera(scene, 0);

        const auto tallIdxOpt = findSceneInstanceByPath(scene, "/World/Geometry/TallBox");
        const auto shortIdxOpt = findSceneInstanceByPath(scene, "/World/Geometry/ShortBox");
        const auto backIdxOpt = findSceneInstanceByPath(scene, "/World/Geometry/BackWall");
        REQUIRE(tallIdxOpt.has_value());
        REQUIRE(shortIdxOpt.has_value());
        REQUIRE(backIdxOpt.has_value());

        const uint32_t tallIdx = *tallIdxOpt;
        const uint32_t shortIdx = *shortIdxOpt;
        const uint32_t backIdx = *backIdxOpt;

        const glm::vec3 tallWorld = scene.getInstances()[tallIdx].worldBounds.getCenter();
        const glm::vec3 shortWorld = scene.getInstances()[shortIdx].worldBounds.getCenter();
        const glm::mat4 vp = h.currentViewProj(640u, 360u);

        float tallU = 0.0f, tallV = 0.0f;
        float shortU = 0.0f, shortV = 0.0f;
        REQUIRE(projectWorldToNormalizedUV(vp, tallWorld, tallU, tallV));
        REQUIRE(projectWorldToNormalizedUV(vp, shortWorld, shortU, shortV));

        const std::array<std::pair<const char*, usd_vk::UpscalerConfig>, 3> modes = {{
            {"Native 1.0", {usd_vk::UpscalerBackend::None, 1.00f, 0.25f, true}},
            {"TAAU 0.67x", {usd_vk::UpscalerBackend::BuiltinTAAU, 0.67f, 0.25f, true}},
            {"TAAU 0.50x", {usd_vk::UpscalerBackend::BuiltinTAAU, 0.50f, 0.25f, true}},
        }};

        for (const auto& [label, cfg] : modes) {
            INFO("Checking pick accuracy in mode: " << label);
            h.renderer.setUpscalerConfig(cfg);
            h.renderFrames(4, 0.0f);

            const auto tallPick = h.renderer.pickAtNormalizedSync(h.context, tallU, tallV);
            REQUIRE(tallPick.hit);
            REQUIRE(tallPick.sceneInstanceIndex == tallIdx);
            const auto& tallProto =
                scene.getPrototypes()[static_cast<size_t>(scene.getInstances()[tallIdx].prototypeId)];
            REQUIRE(tallPick.triangleIndex < tallProto.getTriangleCount());

            const auto shortPick = h.renderer.pickAtNormalizedSync(h.context, shortU, shortV);
            REQUIRE(shortPick.hit);
            REQUIRE(shortPick.sceneInstanceIndex == shortIdx);
            const auto& shortProto =
                scene.getPrototypes()[static_cast<size_t>(scene.getInstances()[shortIdx].prototypeId)];
            REQUIRE(shortPick.triangleIndex < shortProto.getTriangleCount());
        }

        // Verify zero-waitIdle Async Point Pick delivery via callback
        h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true});
        h.renderFrames(2, 0.0f);

        std::vector<usd_vk::GpuPickResult> asyncResults;
        h.renderer.setPickResultCallback(
            [&asyncResults](const usd_vk::GpuPickResult& res) { asyncResults.push_back(res); });

        usd_vk::GpuPickRequest asyncReq{};
        asyncReq.normU = shortU;
        asyncReq.normV = shortV;
        asyncReq.op = usd_vk::SelectionOp::Add;
        asyncReq.userTag = 0xCAFEBABEull;
        h.renderer.requestPointPick(asyncReq);

        // Render 3 frames (no waitIdle between request & delivery inside render loop!)
        for (uint32_t f = 0; f < 3u; ++f) {
            h.renderer.render(h.context, 0.0f);
        }
        h.context.waitIdle();
        REQUIRE(asyncResults.size() == 1u);
        REQUIRE(asyncResults[0].hit);
        REQUIRE_FALSE(asyncResults[0].isMarquee);
        REQUIRE(asyncResults[0].op == usd_vk::SelectionOp::Add);
        REQUIRE(asyncResults[0].userTag == 0xCAFEBABEull);
        REQUIRE(asyncResults[0].sceneInstanceIndex == shortIdx);

        // Verify Hidden Prim Remapping (m_gpuToSceneInstanceIdx shifts cleanly when TallBox is hidden)
        REQUIRE(scene.setPrimVisible("/World/Geometry/TallBox", false));
        h.renderFrames(2, 0.0f);

        const auto shortAfterHide = h.renderer.pickAtNormalizedSync(h.context, shortU, shortV);
        REQUIRE(shortAfterHide.hit);
        REQUIRE(shortAfterHide.sceneInstanceIndex == shortIdx);

        const auto behindHiddenTall = h.renderer.pickAtNormalizedSync(h.context, tallU, tallV);
        REQUIRE(behindHiddenTall.hit);
        REQUIRE(behindHiddenTall.sceneInstanceIndex != tallIdx);
        REQUIRE(behindHiddenTall.sceneInstanceIndex == backIdx);

        // Restore visibility -> TallBox is pickable again
        REQUIRE(scene.setPrimVisible("/World/Geometry/TallBox", true));
        h.renderFrames(2, 0.0f);
        const auto tallRestored = h.renderer.pickAtNormalizedSync(h.context, tallU, tallV);
        REQUIRE(tallRestored.hit);
        REQUIRE(tallRestored.sceneInstanceIndex == tallIdx);

        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }

    // --- Part B: Live MaterialX Procedural G-Buffer Shaders (--mtlx-live-shaders on Scene 03) ---
    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 640u, 360u);

        Scene scene;
        REQUIRE(scene.load(scenePath("03_materialx_nodegraph_showcase.usda").string()));
        h.renderer.setMaterialXLiveShadersEnabled(true);
        h.renderer.setScene(&scene);
        h.applySceneCamera(scene, 0);
        h.renderFrames(4, 0.0f);

        const glm::mat4 vp = h.currentViewProj(640u, 360u);
        uint32_t testedHeroCubes = 0u;
        uint32_t testedHeroSpheres = 0u;
        const auto& instances = scene.getInstances();
        for (size_t i = 0; i < instances.size(); ++i) {
            const auto& inst = instances[i];
            if (!inst.visible || !inst.worldBounds.isValid()) {
                continue;
            }
            const bool isCube = inst.primPath.find("HeroCube") != std::string::npos;
            const bool isSphere = inst.primPath.find("HeroSphere") != std::string::npos;
            if (!isCube && !isSphere) {
                continue;
            }
            // HeroSphere sits slightly behind HeroCube on each pedestal; on right-side pedestals
            // (x > 0), HeroCube partially overlaps the sphere's exact center from MainCamera,
            // so sample the unoccluded upper-right crown of each sphere (and verify GPU == RT).
            const glm::vec3 samplePt = isSphere ? (inst.worldBounds.getCenter() + glm::vec3(0.18f, 0.22f, 0.0f))
                                                : inst.worldBounds.getCenter();
            float u = 0.0f, v = 0.0f;
            if (!projectWorldToNormalizedUV(vp, samplePt, u, v)) {
                continue;
            }
            const auto pick = h.renderer.pickAtNormalizedSync(h.context, u, v);
            const auto rtPick = h.renderer.pickAtNormalizedSync(h.context, u, v, /*forceRaycast=*/true);
            INFO("Live MaterialX hero pick: " << inst.primPath << " at (" << u << ", " << v << ")");
            REQUIRE(pick.hit);
            REQUIRE(rtPick.hit);
            REQUIRE(pick.sceneInstanceIndex == static_cast<uint32_t>(i));
            REQUIRE(rtPick.sceneInstanceIndex == static_cast<uint32_t>(i));
            if (isCube) {
                ++testedHeroCubes;
            } else {
                ++testedHeroSpheres;
            }
        }
        REQUIRE(testedHeroCubes == 4u);
        REQUIRE(testedHeroSpheres == 4u);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }

    // --- Part C: PointInstancer Sub-Instances & Canonical SelectionItem (Scene 04) ---
    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 800u, 450u);

        Scene scene;
        REQUIRE(scene.load(scenePath("04_usd_composition_instancing.usda").string()));
        h.renderer.setScene(&scene);
        h.applySceneCamera(scene, 0);
        h.renderFrames(4, 0.0f);

        const glm::mat4 vp = h.currentViewProj(800u, 450u);
        std::set<int32_t> pickedPointIndices;
        const auto& instances = scene.getInstances();
        for (size_t i = 0; i < instances.size() && pickedPointIndices.size() < 4u; ++i) {
            const auto& inst = instances[i];
            if (!inst.visible || !inst.isPointInstance || !inst.worldBounds.isValid()) {
                continue;
            }
            float u = 0.0f, v = 0.0f;
            if (!projectWorldToNormalizedUV(vp, inst.worldBounds.getCenter(), u, v)) {
                continue;
            }
            const auto pick = h.renderer.pickAtNormalizedSync(h.context, u, v);
            if (!pick.hit) {
                continue;
            }
            const auto item = scene.selectionItemForInstance(pick.sceneInstanceIndex);
            if (item.isPointInstance()) {
                REQUIRE(item.primPath == Scene::canonicalPrimPath(scene.getInstances()[pick.sceneInstanceIndex]));
                REQUIRE(item.primPath.find('[') == std::string::npos);
                pickedPointIndices.insert(item.pointInstanceIndex);
            }
        }
        REQUIRE(pickedPointIndices.size() >= 3u);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}

TEST_CASE("Issue #9 Bitset Marquee, Glass Depth-Layer Cycling (RT & CPU Fallback) & Wireframe Pick/Highlight",
          "[lumen_gi][selection][marquee][raypick][wireframe][VulkanGPUTests]") {
    // --- Part A: Bitset Marquee (Sync & Async) on Scene 01 & Scene 04 ---
    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 640u, 360u);

        Scene cornell;
        REQUIRE(cornell.load(scenePath("01_cornell_box_gi.usda").string()));
        h.renderer.setScene(&cornell);
        h.applySceneCamera(cornell, 0);
        h.renderFrames(3, 0.0f);

        const uint32_t tallIdx = findSceneInstanceByPath(cornell, "/World/Geometry/TallBox").value();
        const uint32_t shortIdx = findSceneInstanceByPath(cornell, "/World/Geometry/ShortBox").value();
        const glm::mat4 vp = h.currentViewProj(640u, 360u);

        float tallU = 0.0f, tallV = 0.0f, shortU = 0.0f, shortV = 0.0f;
        REQUIRE(projectWorldToNormalizedUV(vp, cornell.getInstances()[tallIdx].worldBounds.getCenter(), tallU, tallV));
        REQUIRE(
            projectWorldToNormalizedUV(vp, cornell.getInstances()[shortIdx].worldBounds.getCenter(), shortU, shortV));

        const float u0 = std::min(tallU, shortU) - 0.05f;
        const float v0 = std::min(tallV, shortV) - 0.05f;
        const float u1 = std::max(tallU, shortU) + 0.05f;
        const float v1 = std::max(tallV, shortV) + 0.05f;

        const auto marqueeSync = h.renderer.pickMarqueeNormalizedSync(h.context, u0, v0, u1, v1);
        REQUIRE(marqueeSync.hit);
        REQUIRE(marqueeSync.isMarquee);
        REQUIRE(std::find(marqueeSync.marqueeSceneInstances.begin(), marqueeSync.marqueeSceneInstances.end(),
                          tallIdx) != marqueeSync.marqueeSceneInstances.end());
        REQUIRE(std::find(marqueeSync.marqueeSceneInstances.begin(), marqueeSync.marqueeSceneInstances.end(),
                          shortIdx) != marqueeSync.marqueeSceneInstances.end());

        // Async marquee via requestMarqueePick()
        std::vector<usd_vk::GpuPickResult> asyncMarquee;
        h.renderer.setPickResultCallback(
            [&asyncMarquee](const usd_vk::GpuPickResult& res) { asyncMarquee.push_back(res); });
        h.renderer.requestMarqueePick({u0, v0, u1, v1, usd_vk::SelectionOp::Toggle, 777ull});
        for (uint32_t f = 0; f < 3u; ++f) {
            h.renderer.render(h.context, 0.0f);
        }
        h.context.waitIdle();
        REQUIRE(asyncMarquee.size() == 1u);
        REQUIRE(asyncMarquee[0].isMarquee);
        REQUIRE(asyncMarquee[0].op == usd_vk::SelectionOp::Toggle);
        REQUIRE(asyncMarquee[0].userTag == 777ull);
        REQUIRE(asyncMarquee[0].marqueeSceneInstances == marqueeSync.marqueeSceneInstances);

        // Scene 04 full-frame marquee verifies bitset handles many PointInstancer instances cleanly
        Scene instScene;
        REQUIRE(instScene.load(scenePath("04_usd_composition_instancing.usda").string()));
        h.renderer.setPickResultCallback(nullptr);
        h.renderer.setScene(&instScene);
        h.applySceneCamera(instScene, 0);
        h.renderFrames(3, 0.0f);

        const auto instMarquee = h.renderer.pickMarqueeNormalizedSync(h.context, 0.02f, 0.02f, 0.98f, 0.98f);
        REQUIRE(instMarquee.hit);
        REQUIRE(instMarquee.marqueeSceneInstances.size() >= 10u);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }

    // --- Part B: Glass Depth-Layer Cycling (Hardware-RT selection_ray_pick.comp AND CPU Fallback) ---
    {
        ScopedTempDir tmp("usd_vk_depth_cycle");
        const std::filesystem::path usdaPath = tmp.dir / "layered_glass.usda";
        {
            std::ofstream ofs(usdaPath);
            ofs << "#usda 1.0\n"
                   "(\n"
                   "    defaultPrim = \"World\"\n"
                   "    metersPerUnit = 1.0\n"
                   "    upAxis = \"Y\"\n"
                   ")\n"
                   "def Xform \"World\" {\n"
                   "    def Scope \"Looks\" {\n"
                   "        def Material \"Mat_Glass\" {\n"
                   "            token outputs:surface.connect = </World/Looks/Mat_Glass/PBR.outputs:surface>\n"
                   "            def Shader \"PBR\" {\n"
                   "                uniform token info:id = \"UsdPreviewSurface\"\n"
                   "                color3f inputs:diffuseColor = (0.95, 0.98, 1.0)\n"
                   "                float inputs:roughness = 0.05\n"
                   "                float inputs:ior = 1.5\n"
                   "                float inputs:opacity = 0.15\n"
                   "                token outputs:surface\n"
                   "            }\n"
                   "        }\n"
                   "        def Material \"Mat_Red\" {\n"
                   "            token outputs:surface.connect = </World/Looks/Mat_Red/PBR.outputs:surface>\n"
                   "            def Shader \"PBR\" {\n"
                   "                uniform token info:id = \"UsdPreviewSurface\"\n"
                   "                color3f inputs:diffuseColor = (0.85, 0.12, 0.12)\n"
                   "                float inputs:roughness = 0.5\n"
                   "                token outputs:surface\n"
                   "            }\n"
                   "        }\n"
                   "        def Material \"Mat_Blue\" {\n"
                   "            token outputs:surface.connect = </World/Looks/Mat_Blue/PBR.outputs:surface>\n"
                   "            def Shader \"PBR\" {\n"
                   "                uniform token info:id = \"UsdPreviewSurface\"\n"
                   "                color3f inputs:diffuseColor = (0.12, 0.25, 0.90)\n"
                   "                float inputs:roughness = 0.5\n"
                   "                token outputs:surface\n"
                   "            }\n"
                   "        }\n"
                   "    }\n"
                   "    def DistantLight \"Sun\" {\n"
                   "        float inputs:intensity = 3.0\n"
                   "        bool inputs:normalize = true\n"
                   "    }\n"
                   "    def Mesh \"FrontGlass\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
                   "        rel material:binding = </World/Looks/Mat_Glass>\n"
                   "        int[] faceVertexCounts = [4]\n"
                   "        int[] faceVertexIndices = [0,1,2,3]\n"
                   "        point3f[] points = [(-1.0,-1.0,1.0),(1.0,-1.0,1.0),(1.0,1.0,1.0),(-1.0,1.0,1.0)]\n"
                   "    }\n"
                   "    def Mesh \"MidOpaqueBox\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
                   "        rel material:binding = </World/Looks/Mat_Red>\n"
                   "        int[] faceVertexCounts = [4]\n"
                   "        int[] faceVertexIndices = [0,1,2,3]\n"
                   "        point3f[] points = [(-1.0,-1.0,0.0),(1.0,-1.0,0.0),(1.0,1.0,0.0),(-1.0,1.0,0.0)]\n"
                   "    }\n"
                   "    def Mesh \"BackOpaqueWall\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
                   "        rel material:binding = </World/Looks/Mat_Blue>\n"
                   "        int[] faceVertexCounts = [4]\n"
                   "        int[] faceVertexIndices = [0,1,2,3]\n"
                   "        point3f[] points = [(-1.0,-1.0,-1.5),(1.0,-1.0,-1.5),(1.0,1.0,-1.5),(-1.0,1.0,-1.5)]\n"
                   "    }\n"
                   "}\n";
        }

        for (bool disableRT : {false, true}) {
            INFO("Depth-layer cycling with forceDisableRT=" << disableRT);
            HeadlessHarness h;
            INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/disableRT, 320u, 240u);

            Scene scene;
            REQUIRE(scene.load(usdaPath.string()));
            h.renderer.setScene(&scene);
            h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 4.0f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
            h.renderer.setCameraLens(45.0f, 0.05f, 100.0f);
            h.renderFrames(3, 0.0f);

            const uint32_t glassIdx = findSceneInstanceByPath(scene, "/World/FrontGlass").value();
            const uint32_t midIdx = findSceneInstanceByPath(scene, "/World/MidOpaqueBox").value();
            const uint32_t backIdx = findSceneInstanceByPath(scene, "/World/BackOpaqueWall").value();

            // 1. Default front-most click hits FrontGlass
            const auto p0 = h.renderer.pickAtNormalizedSync(h.context, 0.5f, 0.5f);
            REQUIRE(p0.hit);
            REQUIRE(p0.sceneInstanceIndex == glassIdx);

            // 2. skipTransparentGlass skips FrontGlass -> hits MidOpaqueBox
            const auto pSkipGlass = h.renderer.pickAtNormalizedSync(h.context, 0.5f, 0.5f, true, true);
            REQUIRE(pSkipGlass.hit);
            REQUIRE(pSkipGlass.sceneInstanceIndex == midIdx);

            // 3. Explicit depth-layer cycling via excludeSceneInstances
            const auto p1 = h.renderer.pickAtNormalizedSync(h.context, 0.5f, 0.5f, false, false, {glassIdx});
            REQUIRE(p1.hit);
            REQUIRE(p1.sceneInstanceIndex == midIdx);

            const auto p2 = h.renderer.pickAtNormalizedSync(h.context, 0.5f, 0.5f, false, false, {glassIdx, midIdx});
            REQUIRE(p2.hit);
            REQUIRE(p2.sceneInstanceIndex == backIdx);

            const auto p3 =
                h.renderer.pickAtNormalizedSync(h.context, 0.5f, 0.5f, false, false, {glassIdx, midIdx, backIdx});
            REQUIRE_FALSE(p3.hit);

            // 4. Async ray pick with exclusion list
            std::vector<usd_vk::GpuPickResult> rayAsync;
            h.renderer.setPickResultCallback([&rayAsync](const usd_vk::GpuPickResult& r) { rayAsync.push_back(r); });
            usd_vk::GpuPickRequest rReq{};
            rReq.normU = 0.5f;
            rReq.normV = 0.5f;
            rReq.excludeSceneInstances = {glassIdx};
            rReq.userTag = 999ull;
            h.renderer.requestPointPick(rReq);
            for (uint32_t f = 0; f < 3u; ++f) {
                h.renderer.render(h.context, 0.0f);
            }
            h.context.waitIdle();
            REQUIRE(rayAsync.size() == 1u);
            REQUIRE(rayAsync[0].hit);
            REQUIRE(rayAsync[0].sceneInstanceIndex == midIdx);
            REQUIRE(rayAsync[0].userTag == 999ull);

            REQUIRE(h.context.getValidationErrorCount() == 0u);
        }
    }

    // --- Part C: Wireframe Mode Pick, Marquee & Visual Highlight ---
    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 640u, 360u);

        Scene scene;
        REQUIRE(scene.load(scenePath("01_cornell_box_gi.usda").string()));
        h.renderer.setScene(&scene);
        h.applySceneCamera(scene, 0);
        h.renderer.setWireframeMode(true);
        h.renderFrames(3, 0.0f);

        const uint32_t tallIdx = findSceneInstanceByPath(scene, "/World/Geometry/TallBox").value();
        const uint32_t shortIdx = findSceneInstanceByPath(scene, "/World/Geometry/ShortBox").value();
        const glm::mat4 vp = h.currentViewProj(640u, 360u);

        float tallU = 0.0f, tallV = 0.0f, shortU = 0.0f, shortV = 0.0f;
        REQUIRE(projectWorldToNormalizedUV(vp, scene.getInstances()[tallIdx].worldBounds.getCenter(), tallU, tallV));
        REQUIRE(projectWorldToNormalizedUV(vp, scene.getInstances()[shortIdx].worldBounds.getCenter(), shortU, shortV));

        // Wireframe pick works via RT ray pick / CPU fallback
        const auto wfPick = h.renderer.pickAtNormalizedSync(h.context, tallU, tallV);
        REQUIRE(wfPick.hit);
        REQUIRE(wfPick.sceneInstanceIndex == tallIdx);

        // Wireframe marquee works via CPU bounds/vertex projection
        const auto wfMarquee = h.renderer.pickMarqueeNormalizedSync(
            h.context, std::min(tallU, shortU) - 0.05f, std::min(tallV, shortV) - 0.05f,
            std::max(tallU, shortU) + 0.05f, std::max(tallV, shortV) + 0.05f);
        REQUIRE(wfMarquee.hit);
        REQUIRE(std::find(wfMarquee.marqueeSceneInstances.begin(), wfMarquee.marqueeSceneInstances.end(), tallIdx) !=
                wfMarquee.marqueeSceneInstances.end());

        // Wireframe highlight paints selected mesh edges in primary orange (#FF7A1A)
        uint32_t w = 0u, hgt = 0u;
        std::vector<uint8_t> wfBase, wfSel;
        REQUIRE(h.renderer.captureCompositeRGBA8(h.context, w, hgt, wfBase));

        usd_vk::SelectionSet sel;
        sel.setSingle("/World/Geometry/TallBox");
        h.renderer.setSelection(sel);
        h.renderFrames(2, 0.0f);
        REQUIRE(h.renderer.captureCompositeRGBA8(h.context, w, hgt, wfSel));

        uint32_t orangePixels = 0u;
        for (size_t i = 0; i + 3 < wfSel.size(); i += 4) {
            const uint8_t r = wfSel[i + 0u];
            const uint8_t g = wfSel[i + 1u];
            const uint8_t b = wfSel[i + 2u];
            if (r > 200u && g > 80u && g < 175u && b < 80u &&
                (wfSel[i] != wfBase[i] || wfSel[i + 1] != wfBase[i + 1] || wfSel[i + 2] != wfBase[i + 2])) {
                ++orangePixels;
            }
        }
        SPDLOG_INFO("Wireframe selection highlight orange pixels: {}", orangePixels);
        REQUIRE(orangePixels > 100u);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}

TEST_CASE("Issue #9 Selection Outline Visibility, Zero HDR Contamination, GPU Timestamp Budgets & Resize/TAAU VMA Leak "
          "Safety",
          "[lumen_gi][selection][highlight][timestamps][vma][VulkanGPUTests]") {
    // --- Part A: Outline Visibility in captureCompositeRGBA8 vs Exact 0.0 Diff in captureLinearHDR ---
    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 640u, 360u);

        Scene scene;
        REQUIRE(scene.load(scenePath("01_cornell_box_gi.usda").string()));
        h.renderer.setScene(&scene);
        h.applySceneCamera(scene, 0);
        // Albedo view is strictly deterministic -> enables exact 0.0 bit-for-bit HDR equality proof across frames!
        h.renderer.setDebugView(usd_vk::DebugView::Albedo);
        h.renderFrames(3, 0.0f);

        uint32_t w = 0u, hgt = 0u;
        std::vector<float> hdrUnselected, hdrSelected;
        std::vector<uint8_t> compUnselected, compSelected, compDisabled;

        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrUnselected));
        REQUIRE(h.renderer.captureCompositeRGBA8(h.context, w, hgt, compUnselected));

        // ShortBox = secondary cyan (#38BDF8), TallBox = primary orange (#FF7A1A)
        usd_vk::SelectionSet sel;
        sel.add("/World/Geometry/ShortBox");
        sel.add("/World/Geometry/TallBox");
        h.renderer.setSelection(sel);
        h.renderFrames(2, 0.0f);

        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrSelected));
        REQUIRE(h.renderer.captureCompositeRGBA8(h.context, w, hgt, compSelected));

        // 1. GUARANTEED 0.0 contamination of linear HDR output (--exr-out / captureLinearHDR)
        REQUIRE(hdrSelected.size() == hdrUnselected.size());
        float maxHdrDiff = 0.0f;
        for (size_t i = 0; i < hdrSelected.size(); ++i) {
            maxHdrDiff = std::max(maxHdrDiff, std::abs(hdrSelected[i] - hdrUnselected[i]));
        }
        REQUIRE(maxHdrDiff == 0.0f);

        // 2. Crisp primary orange & secondary cyan outlines visible in captureCompositeRGBA8()
        uint32_t orangeOutlinePx = 0u;
        uint32_t cyanOutlinePx = 0u;
        for (size_t i = 0; i + 3 < compSelected.size(); i += 4) {
            const uint8_t r = compSelected[i + 0u];
            const uint8_t g = compSelected[i + 1u];
            const uint8_t b = compSelected[i + 2u];
            const bool changed =
                (r != compUnselected[i + 0u]) || (g != compUnselected[i + 1u]) || (b != compUnselected[i + 2u]);
            if (!changed)
                continue;
            if (r > 210u && g > 85u && g < 175u && b < 75u) {
                ++orangeOutlinePx;
            } else if (r < 110u && g > 150u && b > 210u) {
                ++cyanOutlinePx;
            }
        }
        SPDLOG_INFO("Post-tonemap selection outline pixels: primaryOrange={}, secondaryCyan={}", orangeOutlinePx,
                    cyanOutlinePx);
        REQUIRE(orangeOutlinePx > 250u);
        REQUIRE(cyanOutlinePx > 150u);

        // 3. Outline toggle OFF produces exact unselected composite
        h.renderer.setSelectionOutlineEnabled(false);
        REQUIRE(h.renderer.captureCompositeRGBA8(h.context, w, hgt, compDisabled));
        REQUIRE(compDisabled == compUnselected);
        h.renderer.setSelectionOutlineEnabled(true);

        // 4. TAAU 0.67x & 0.50x jitter-compensated outline visibility + zero validation errors
        for (float scale : {0.67f, 0.50f}) {
            h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::BuiltinTAAU, scale, 0.25f, true});
            h.renderFrames(4, 0.0f);
            std::vector<uint8_t> compTaau;
            REQUIRE(h.renderer.captureCompositeRGBA8(h.context, w, hgt, compTaau));
            uint32_t taauOrange = 0u;
            for (size_t i = 0; i + 3 < compTaau.size(); i += 4) {
                if (compTaau[i + 0u] > 210u && compTaau[i + 1u] > 85u && compTaau[i + 1u] < 175u &&
                    compTaau[i + 2u] < 75u) {
                    ++taauOrange;
                }
            }
            SPDLOG_INFO("TAAU {:.2f}x selection outline orange pixels: {}", scale, taauOrange);
            REQUIRE(taauOrange > 200u);
        }

        // 5. GPU Timestamp Budgets (< 0.1 ms PickCopy, < 0.25 ms SelectionHighlight, 0.0 ms idle skip)
        h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true});
        h.renderer.setDebugView(usd_vk::DebugView::Final);
        if (h.renderer.isGpuProfilerSupported()) {
            double bestHighlightMs = 1e9;
            double bestPickMs = 1e9;
            bool sawHighlight = false;
            bool sawPick = false;
            for (int iter = 0; iter < 6; ++iter) {
                h.renderer.requestPointPick(
                    {0.5f, 0.5f, usd_vk::SelectionOp::Replace, false, false, {}, static_cast<uint64_t>(iter)});
                h.renderer.render(h.context, 0.0f);
                for (const auto& t : h.renderer.getGpuPassTimings()) {
                    if (t.name == "SelectionHighlight") {
                        sawHighlight = true;
                        bestHighlightMs = std::min(bestHighlightMs, t.durationMs);
                    }
                    if (t.name == "PickCopy") {
                        sawPick = true;
                        bestPickMs = std::min(bestPickMs, t.durationMs);
                    }
                }
            }
            h.context.waitIdle();
            SPDLOG_INFO("Issue #9 GPU Pass Timings: PickCopy={:.4f} ms (budget <0.10 ms), SelectionHighlight={:.4f} ms "
                        "(budget <0.25 ms)",
                        bestPickMs, bestHighlightMs);
            REQUIRE(sawHighlight);
            REQUIRE(sawPick);
            CHECK(bestPickMs < 0.10);
            CHECK(bestHighlightMs < 0.25);

            // Idle skip check: clearing selection skips SelectionHighlight completely (0.00 ms)
            h.renderer.setSelection(usd_vk::SelectionSet{});
            for (int iter = 0; iter < 4; ++iter) {
                h.renderer.render(h.context, 0.0f);
            }
            h.context.waitIdle();
            bool sawIdleHighlight = false;
            for (const auto& t : h.renderer.getGpuPassTimings()) {
                if (t.name == "SelectionHighlight") {
                    sawIdleHighlight = true;
                }
            }
            REQUIRE_FALSE(sawIdleHighlight);
        }

        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }

    // --- Part B: Zero VMA Leaks & Zero Validation Errors Across Resizes, TAAU Switches & Shader Hot-Reload ---
    {
        usd_vk::test::ScopedVulkanTestContext fx(640, 360, /*enableValidation=*/true, "SelectionVmaLeakTest");
        SKIP_IF_NO_DISPLAY(fx);
        REQUIRE(fx.ready());

        const uint64_t vmaBefore = fx.context.getVmaAllocatedBytes();
        {
            Scene scene;
            REQUIRE(scene.load(scenePath("01_cornell_box_gi.usda").string()));

            Renderer renderer;
            REQUIRE(renderer.initialize(fx.context));
            Camera camera;
            camera.frameBounds(scene.getMinBounds(), scene.getMaxBounds(), 45.0f);
            renderer.setCamera(&camera);
            renderer.setScene(&scene);

            usd_vk::SelectionSet sel;
            sel.setSingle("/World/Geometry/TallBox");
            renderer.setSelection(sel);

            // Render + pick + marquee across TAAU switches, resizes & shader hot-reload
            renderer.render(fx.context, 0.0f);
            renderer.render(fx.context, 0.0f);
            (void)renderer.pickAtNormalizedSync(fx.context, 0.5f, 0.5f);
            (void)renderer.pickMarqueeNormalizedSync(fx.context, 0.1f, 0.1f, 0.9f, 0.9f);

            renderer.setUpscalerConfig({usd_vk::UpscalerBackend::BuiltinTAAU, 0.50f, 0.25f, true});
            renderer.render(fx.context, 0.0f);
            renderer.render(fx.context, 0.0f);

            renderer.notifyFramebufferResized(800u, 450u);
            REQUIRE(renderer.handleResize(fx.context));
            renderer.render(fx.context, 0.0f);
            renderer.render(fx.context, 0.0f);

            renderer.setUpscalerConfig({usd_vk::UpscalerBackend::BuiltinTAAU, 0.67f, 0.25f, true});
            renderer.render(fx.context, 0.0f);
            REQUIRE(renderer.pollShaderHotReload(fx.context, /*forceImmediate=*/true));
            renderer.render(fx.context, 0.0f);

            renderer.setUpscalerConfig({usd_vk::UpscalerBackend::None, 1.00f, 0.25f, true});
            renderer.render(fx.context, 0.0f);
            renderer.cleanup(fx.context);
        }
        fx.context.waitIdle();
        const uint64_t vmaAfter = fx.context.getVmaAllocatedBytes();
        REQUIRE(vmaAfter <= vmaBefore);
        REQUIRE(fx.context.getValidationErrorCount() == 0u);
    }
}

// ============================================================================
// Issue #3C / #5A-2 / #5B-1 GPU Regression Tests
// ============================================================================

namespace {

void writeBc4DdsForGpuTest(const std::filesystem::path& path, uint32_t width, uint32_t height,
                           const std::function<void(uint32_t bx, uint32_t by, uint8_t outBlock[8])>& fillBlock) {
    const uint32_t bw = (width + 3u) / 4u;
    const uint32_t bh = (height + 3u) / 4u;
    std::vector<uint8_t> buf(148u + static_cast<size_t>(bw) * bh * 8u, 0u);
    std::memcpy(buf.data(), "DDS ", 4u);
    auto putU32 = [&](size_t off, uint32_t v) { std::memcpy(buf.data() + off, &v, 4u); };
    putU32(4u, 124u);
    putU32(8u, 0x000A1007u);
    putU32(12u, height);
    putU32(16u, width);
    putU32(28u, 1u);
    putU32(76u, 32u);
    putU32(80u, 0x4u);
    std::memcpy(buf.data() + 84u, "DX10", 4u);
    putU32(108u, 0x1000u);
    putU32(128u, 80u); // DXGI_FORMAT_BC4_UNORM
    putU32(132u, 3u);
    putU32(140u, 1u);

    size_t dst = 148u;
    for (uint32_t by = 0u; by < bh; ++by) {
        for (uint32_t bx = 0u; bx < bw; ++bx) {
            fillBlock(bx, by, buf.data() + dst);
            dst += 8u;
        }
    }
    std::ofstream ofs(path, std::ios::binary);
    REQUIRE(ofs.good());
    ofs.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    REQUIRE(ofs.good());
}

void encodeUniformBc4ForGpuTest(uint8_t value, uint8_t outBlock[8]) {
    outBlock[0] = value;
    outBlock[1] = value;
    std::memset(outBlock + 2, 0, 6u);
}

void encodeKnitBc4ForGpuTest(uint8_t yarnVal, uint8_t holeVal, uint8_t outBlock[8]) {
    outBlock[0] = yarnVal;
    outBlock[1] = holeVal;
    uint64_t bits = 0ull;
    for (uint32_t t = 0u; t < 16u; ++t) {
        bits |= (((t < 12u) ? 0ull : 1ull) << (3u * t));
    }
    for (uint32_t i = 0u; i < 6u; ++i) {
        outBlock[2u + i] = static_cast<uint8_t>((bits >> (8u * i)) & 0xFFu);
    }
}

} // namespace

TEST_CASE("Test 20 (Issue #3C): Zero-TLAS resting motion-vector flush & headless play->pause zero motion",
          "[lumen_gi][motion][issue3][VulkanGPUTests]") {
    ScopedTempDir tmp("issue3c_gpu_motion");
    const std::filesystem::path sceneFile = tmp.dir / "moving_rigid_and_curve.usda";
    {
        std::ofstream ofs(sceneFile);
        REQUIRE(ofs.good());
        ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    startTimeCode = 1
    endTimeCode = 3
    timeCodesPerSecond = 24
    metersPerUnit = 1.0
    upAxis = "Y"
)

def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_Box" {
            token outputs:surface.connect = </World/Looks/Mat_Box/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.7, 0.3, 0.2)
                float inputs:roughness = 0.6
                token outputs:surface
            }
        }
        def Material "Mat_Bg" {
            token outputs:surface.connect = </World/Looks/Mat_Bg/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.2, 0.2, 0.25)
                float inputs:roughness = 0.8
                token outputs:surface
            }
        }
    }

    def DistantLight "Sun" {
        color3f inputs:color = (1.0, 1.0, 1.0)
        float inputs:intensity = 4.0
        bool inputs:normalize = true
        float3 xformOp:rotateXYZ = (-45, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }

    def Mesh "Backdrop" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Bg>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-4, -2, -2), (4, -2, -2), (4, 4, -2), (-4, 4, -2)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }

    def Mesh "MovingBox" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Box>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-0.4, -0.4, 0.4), (0.4, -0.4, 0.4), (0.4, 0.4, 0.4), (-0.4, 0.4, 0.4)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
        double3 xformOp:translate.timeSamples = {
            1: (-0.4, 0.4, 0.0),
            2: (0.2, 0.4, 0.0),
            3: (0.6, 0.4, 0.0),
        }
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
}
)usda";
    }

    // --- Part A: Direct SceneGpuBridge zero-TLAS flush contract ---
    {
        usd_vk::test::ScopedVulkanTestContext fx(320, 240, /*enableValidation=*/true, "Issue3CBridgeTest");
        SKIP_IF_NO_DISPLAY(fx);
        REQUIRE(fx.ready());

        usd_vk::SceneGpuBridge bridge;
        REQUIRE(bridge.initialize(fx.context, /*enableRT=*/true));

        Scene scene;
        usd_vk::SceneLoadOptions opts{};
        opts.initialTimeCode = 1.0;
        REQUIRE(scene.load(sceneFile.string(), opts));

        const usd_vk::SceneSyncFlags f0 = bridge.syncScene(fx.context, &scene);
        REQUIRE(f0.geometryRebuilt);
        REQUIRE_FALSE(bridge.hasPendingMotion());
        const uint64_t tlasAfterLoad = bridge.getTlasBuildCount();
        const uint64_t flushesAfterLoad = bridge.getMotionFlushCount();

        // Advance timeCode 1 -> 2: rigid transform moves -> hasPendingMotion becomes true
        REQUIRE(scene.setTimeCode(2.0));
        const usd_vk::SceneSyncFlags f1 = bridge.syncScene(fx.context, &scene);
        REQUIRE_FALSE(f1.geometryRebuilt);
        REQUIRE(f1.transformsUpdated);
        REQUIRE(bridge.hasPendingMotion());
        const uint64_t tlasAfterStep = bridge.getTlasBuildCount();
        REQUIRE(bridge.isRayTracingActive());
        REQUIRE(tlasAfterStep == tlasAfterLoad + 1u);

        // Pause WITHOUT calling scene.clearTransformMotionHistory() (simulates headless Scene+Renderer):
        // Next syncScene() MUST take the lightweight zero-TLAS resting motion-vector flush fast path!
        const usd_vk::SceneSyncFlags f2 = bridge.syncScene(fx.context, &scene);
        REQUIRE_FALSE(f2.geometryRebuilt);
        REQUIRE_FALSE(f2.transformsUpdated);
        REQUIRE_FALSE(f2.cullInstancesDirty);
        REQUIRE(bridge.getTlasBuildCount() == tlasAfterStep); // ZERO TLAS rebuild!
        REQUIRE(bridge.getMotionFlushCount() == flushesAfterLoad + 1u);
        REQUIRE_FALSE(bridge.hasPendingMotion());

        // Subsequent static frame is a pure O(1) no-op
        const usd_vk::SceneSyncFlags f3 = bridge.syncScene(fx.context, &scene);
        REQUIRE_FALSE(f3.geometryRebuilt);
        REQUIRE_FALSE(f3.transformsUpdated);
        REQUIRE(bridge.getTlasBuildCount() == tlasAfterStep);
        REQUIRE(bridge.getMotionFlushCount() == flushesAfterLoad + 1u);

        bridge.cleanup(fx.context);
        REQUIRE(fx.context.getValidationErrorCount() == 0u);
    }

    // --- Part B: End-to-end Renderer DebugView::MotionVectors play -> pause zero-motion proof ---
    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 640u, 360u);

        Scene scene;
        usd_vk::SceneLoadOptions opts{};
        opts.initialTimeCode = 1.0;
        REQUIRE(scene.load(sceneFile.string(), opts));

        h.renderer.setScene(&scene);
        h.renderer.setDebugView(usd_vk::DebugView::MotionVectors);
        h.camera.setFromPose(glm::vec3(0.0f, 0.5f, 3.2f), glm::vec3(0.0f, 0.4f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        h.activeFovY = 45.0f;
        h.activeNear = 0.05f;
        h.activeFar = 50.0f;
        h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);

        uint32_t w = 0u, hgt = 0u;
        std::vector<float> motHdr;

        // Initial static frame at t=1: zero motion on MovingBox
        h.renderFrames(2, 0.0f);
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, motHdr));
        const glm::mat4 vp = h.currentViewProj(w, hgt);
        const ImageStats staticBox = sampleWorldROI(motHdr, w, hgt, vp, glm::vec3(-0.4f, 0.4f, 0.4f), 20);
        REQUIRE(staticBox.nonFiniteCount == 0u);
        REQUIRE(staticBox.maxVal.r < 1e-3f);
        REQUIRE(staticBox.maxVal.g < 1e-3f);

        // Advance t=1 -> t=2: strong non-zero horizontal motion on MovingBox, zero on Backdrop
        REQUIRE(scene.setTimeCode(2.0));
        h.renderFrames(1, 1.0f / 24.0f);
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, motHdr));
        const ImageStats movingBox = sampleWorldROI(motHdr, w, hgt, vp, glm::vec3(0.2f, 0.4f, 0.4f), 20);
        const ImageStats bgDuringMove = sampleWorldROI(motHdr, w, hgt, vp, glm::vec3(-1.8f, 1.2f, -2.0f), 16);
        REQUIRE(movingBox.nonFiniteCount == 0u);
        REQUIRE(movingBox.mean.r > 0.25f);
        REQUIRE(bgDuringMove.maxVal.r < 1e-3f);

        // Pause at t=2 WITHOUT calling scene.clearTransformMotionHistory():
        // GPU zero-TLAS flush MUST zero MovingBox's resting motion vector on the very first paused frame!
        h.renderFrames(1, 1.0f / 24.0f);
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, motHdr));
        const ImageStats pausedBox1 = sampleWorldROI(motHdr, w, hgt, vp, glm::vec3(0.2f, 0.4f, 0.4f), 20);
        REQUIRE(pausedBox1.nonFiniteCount == 0u);
        REQUIRE(pausedBox1.maxVal.r < 1e-3f);
        REQUIRE(pausedBox1.maxVal.g < 1e-3f);

        // Second paused frame remains zero
        h.renderFrames(1, 1.0f / 24.0f);
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, motHdr));
        const ImageStats pausedBox2 = sampleWorldROI(motHdr, w, hgt, vp, glm::vec3(0.2f, 0.4f, 0.4f), 20);
        REQUIRE(pausedBox2.nonFiniteCount == 0u);
        REQUIRE(pausedBox2.maxVal.r < 1e-3f);
        REQUIRE(pausedBox2.maxVal.g < 1e-3f);

        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}

TEST_CASE("Test 21 (Issue #5A-2 + #5B-1): Knit BC4 sweater vs glass reflections, --no-rt backlit parity & "
          "BasisCurves <1.5cm shadow acne skip",
          "[lumen_gi][materials][curves][issue5][VulkanGPUTests]") {
    ScopedTempDir tmp("issue5_gpu");

    // --- Part A (Issue #5A-2): Knit BC4 sweater stays matte (non-refractive) vs Clear Glass refracts bright backer ---
    {
        const std::filesystem::path knitOp = tmp.dir / "knit_op.dds";
        const std::filesystem::path knitRg = tmp.dir / "knit_rg.dds";
        const std::filesystem::path glassOp = tmp.dir / "glass_op.dds";
        const std::filesystem::path glassRg = tmp.dir / "glass_rg.dds";
        const std::filesystem::path skyOp = tmp.dir / "sky_op.dds";
        const std::filesystem::path skyRg = tmp.dir / "sky_rg.dds";

        writeBc4DdsForGpuTest(knitOp, 32u, 32u,
                              [](uint32_t, uint32_t, uint8_t b[8]) { encodeKnitBc4ForGpuTest(240u, 20u, b); });
        writeBc4DdsForGpuTest(knitRg, 32u, 32u,
                              [](uint32_t, uint32_t, uint8_t b[8]) { encodeUniformBc4ForGpuTest(190u, b); });
        writeBc4DdsForGpuTest(glassOp, 32u, 32u,
                              [](uint32_t, uint32_t, uint8_t b[8]) { encodeUniformBc4ForGpuTest(20u, b); });
        writeBc4DdsForGpuTest(glassRg, 32u, 32u,
                              [](uint32_t, uint32_t, uint8_t b[8]) { encodeUniformBc4ForGpuTest(12u, b); });
        writeBc4DdsForGpuTest(skyOp, 32u, 32u,
                              [](uint32_t, uint32_t, uint8_t b[8]) { encodeUniformBc4ForGpuTest(140u, b); });
        writeBc4DdsForGpuTest(skyRg, 32u, 32u,
                              [](uint32_t, uint32_t, uint8_t b[8]) { encodeUniformBc4ForGpuTest(170u, b); });

        const std::filesystem::path matSceneFile = tmp.dir / "knit_vs_glass.usda";
        {
            std::ofstream ofs(matSceneFile);
            REQUIRE(ofs.good());
            ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_BrightBacker" {
            token outputs:surface.connect = </World/Looks/Mat_BrightBacker/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (1.0, 1.0, 1.0)
                color3f inputs:emissiveColor = (8.0, 8.0, 8.0)
                float inputs:roughness = 0.9
                token outputs:surface
            }
        }
        def Material "Mat_SweaterKnit" {
            token outputs:surface.connect = </World/Looks/Mat_SweaterKnit/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.45, 0.06, 0.06)
                float inputs:roughness.connect = </World/Looks/Mat_SweaterKnit/Rg.outputs:r>
                float inputs:opacity.connect = </World/Looks/Mat_SweaterKnit/Op.outputs:r>
                token outputs:surface
            }
            def Shader "Rg" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./knit_rg.dds@
                float outputs:r
            }
            def Shader "Op" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./knit_op.dds@
                float outputs:r
            }
        }
        def Material "Mat_ClearGlass" {
            token outputs:surface.connect = </World/Looks/Mat_ClearGlass/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.96, 0.98, 1.0)
                float inputs:roughness.connect = </World/Looks/Mat_ClearGlass/Rg.outputs:r>
                float inputs:opacity.connect = </World/Looks/Mat_ClearGlass/Op.outputs:r>
                token outputs:surface
            }
            def Shader "Rg" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./glass_rg.dds@
                float outputs:r
            }
            def Shader "Op" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./glass_op.dds@
                float outputs:r
            }
        }
        def Material "Mat_BacklitSkylight" {
            token outputs:surface.connect = </World/Looks/Mat_BacklitSkylight/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.90, 0.93, 0.98)
                float inputs:roughness.connect = </World/Looks/Mat_BacklitSkylight/Rg.outputs:r>
                float inputs:opacity.connect = </World/Looks/Mat_BacklitSkylight/Op.outputs:r>
                token outputs:surface
            }
            def Shader "Rg" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./sky_rg.dds@
                float outputs:r
            }
            def Shader "Op" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./sky_op.dds@
                float outputs:r
            }
        }
    }

    def DistantLight "FrontSun" {
        color3f inputs:color = (1.0, 1.0, 1.0)
        float inputs:intensity = 3.0
        bool inputs:normalize = true
        float3 xformOp:rotateXYZ = (-20, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }

    def Mesh "BrightBacker" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_BrightBacker>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-4, -2, -1.0), (4, -2, -1.0), (4, 2, -1.0), (-4, 2, -1.0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }

    def Mesh "SweaterPanel" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_SweaterKnit>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1.8, -0.7, 0.0), (-0.4, -0.7, 0.0), (-0.4, 0.7, 0.0), (-1.8, 0.7, 0.0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
        texCoord2f[] primvars:st = [(0, 0), (1, 0), (1, 1), (0, 1)] (interpolation = "vertex")
    }

    def Mesh "GlassPanel" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_ClearGlass>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(0.4, -0.7, 0.0), (1.8, -0.7, 0.0), (1.8, 0.7, 0.0), (0.4, 0.7, 0.0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
        texCoord2f[] primvars:st = [(0, 0), (1, 0), (1, 1), (0, 1)] (interpolation = "vertex")
    }

    def Mesh "SkylightPanel" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_BacklitSkylight>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-0.3, -0.7, 0.0), (0.3, -0.7, 0.0), (0.3, 0.7, 0.0), (-0.3, 0.7, 0.0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
        texCoord2f[] primvars:st = [(0, 0), (1, 0), (1, 1), (0, 1)] (interpolation = "vertex")
    }
}
)usda";
        }

        // RT=ON: Verify SweaterPanel has matte/non-refractive reflections while GlassPanel refracts BrightBacker
        {
            HeadlessHarness h;
            INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 640u, 360u);

            Scene scene;
            REQUIRE(scene.load(matSceneFile.string()));
            h.renderer.setScene(&scene);
            h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 3.6f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
            h.activeFovY = 45.0f;
            h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);
            h.renderer.setDebugView(usd_vk::DebugView::Reflections);
            h.renderFrames(12, 0.0f);

            uint32_t w = 0u, hgt = 0u;
            std::vector<float> reflHdr;
            REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, reflHdr));
            const glm::mat4 vp = h.currentViewProj(w, hgt);

            const ImageStats sweaterRefl = sampleWorldROI(reflHdr, w, hgt, vp, glm::vec3(-1.1f, 0.0f, 0.0f), 20);
            const ImageStats glassRefl = sampleWorldROI(reflHdr, w, hgt, vp, glm::vec3(1.1f, 0.0f, 0.0f), 20);
            SPDLOG_INFO("Issue #5A-2 Reflections: sweaterMeanLum={:.4f}, glassMeanLum={:.4f} (rtActive={})",
                        sweaterRefl.meanLuminance, glassRefl.meanLuminance, h.renderer.isRayTracingActive());

            REQUIRE(sweaterRefl.nonFiniteCount == 0u);
            REQUIRE(glassRefl.nonFiniteCount == 0u);
            REQUIRE(h.renderer.isRayTracingActive());
            // Knit sweater MUST NOT refract the 8.0 emissive white backer!
            REQUIRE(sweaterRefl.meanLuminance < 0.25f);
            // Smooth clear glass MUST refract/transmit the bright white backer!
            REQUIRE(glassRefl.meanLuminance > 1.0f);
            REQUIRE(glassRefl.meanLuminance > sweaterRefl.meanLuminance * 5.0f);
            REQUIRE(h.context.getValidationErrorCount() == 0u);
        }

        // --no-rt parity: Backlit translucent skylight must not be mis-treated as refractive glass in fallback shader
        {
            HeadlessHarness h;
            INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/true, 640u, 360u);

            Scene scene;
            REQUIRE(scene.load(matSceneFile.string()));
            h.renderer.setScene(&scene);
            h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 3.6f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
            h.activeFovY = 45.0f;
            h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);
            h.renderer.setDebugView(usd_vk::DebugView::Final);
            h.renderFrames(8, 0.0f);

            uint32_t w = 0u, hgt = 0u;
            std::vector<float> fallbackHdr;
            REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, fallbackHdr));
            const glm::mat4 vp = h.currentViewProj(w, hgt);

            const ImageStats skylightFb = sampleWorldROI(fallbackHdr, w, hgt, vp, glm::vec3(0.0f, 0.0f, 0.0f), 14);
            const ImageStats sweaterFb = sampleWorldROI(fallbackHdr, w, hgt, vp, glm::vec3(-1.1f, 0.0f, 0.0f), 18);
            REQUIRE(skylightFb.nonFiniteCount == 0u);
            REQUIRE(sweaterFb.nonFiniteCount == 0u);
            REQUIRE(skylightFb.meanLuminance > 0.05f);
            REQUIRE(sweaterFb.mean.r > sweaterFb.mean.g * 2.0f); // Red knit sweater stays matte red in fallback too!
            REQUIRE(h.context.getValidationErrorCount() == 0u);
        }
    }

    // --- Part B (Issue #5B-1): Non-opaque BasisCurves < 1.5 cm acne skip vs >= 1.5 cm macro curve vs 7mm solid mesh ---
    {
        const std::filesystem::path shadowSceneFile = tmp.dir / "curve_shadow_threshold.usda";
        {
            std::ofstream ofs(shadowSceneFile);
            REQUIRE(ofs.good());
            // DistantLight rotateXYZ=(-12, 0, 0) emits along (0, -0.2079, -0.9781), so floor->sun ray is
            // L = (0, +0.2079, +0.9781). From floor target z = +0.001:
            //   - Strip 1 (x = -0.06): BasisCurves fence at z = +0.008 -> ray hit t ~= 7.2 mm (< 15 mm -> SKIP!)
            //   - Strip 2 (x =  0.00): BasisCurves fence at z = +0.060 -> ray hit t ~= 60.3 mm (>= 15 mm -> SHADOW!)
            //   - Strip 3 (x = +0.06): Solid mesh wall at z = +0.008 -> ray hit t ~= 7.2 mm (solid mesh -> SHADOW!)
            //   - Control (x = -0.12): Unoccluded sunlit red floor
            ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_RedFloor" {
            token outputs:surface.connect = </World/Looks/Mat_RedFloor/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.75, 0.15, 0.12)
                float inputs:roughness = 0.85
                token outputs:surface
            }
        }
        def Material "Mat_DarkOccluder" {
            token outputs:surface.connect = </World/Looks/Mat_DarkOccluder/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.15, 0.15, 0.15)
                float inputs:roughness = 0.90
                token outputs:surface
            }
        }
    }

    def DistantLight "LowSun" {
        color3f inputs:color = (1.0, 1.0, 1.0)
        float inputs:intensity = 10.0
        float inputs:angle = 0.1
        bool inputs:normalize = true
        float3 xformOp:rotateXYZ = (-12, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }

    def Mesh "Floor" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_RedFloor>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1.0, 0.0, -1.0), (1.0, 0.0, -1.0), (1.0, 0.0, 1.0), (-1.0, 0.0, 1.0)]
        normal3f[] normals = [(0, 1, 0), (0, 1, 0), (0, 1, 0), (0, 1, 0)] (interpolation = "vertex")
    }

    def BasisCurves "NearCurvesFence" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_DarkOccluder>
        uniform token type = "linear"
        int[] curveVertexCounts = [2, 2, 2, 2, 2, 2]
        float[] widths = [0.0016, 0.0016, 0.0016, 0.0016, 0.0016, 0.0016, 0.0016, 0.0016, 0.0016, 0.0016, 0.0016, 0.0016] (interpolation = "vertex")
        point3f[] points = [
            (-0.085, 0.0035, 0.008), (-0.035, 0.0035, 0.008),
            (-0.085, 0.0047, 0.008), (-0.035, 0.0047, 0.008),
            (-0.085, 0.0059, 0.008), (-0.035, 0.0059, 0.008),
            (-0.085, 0.0071, 0.008), (-0.035, 0.0071, 0.008),
            (-0.085, 0.0083, 0.008), (-0.035, 0.0083, 0.008),
            (-0.085, 0.0095, 0.008), (-0.035, 0.0095, 0.008)
        ]
    }

    def BasisCurves "FarCurvesFence" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_DarkOccluder>
        uniform token type = "linear"
        int[] curveVertexCounts = [2, 2, 2, 2, 2, 2, 2, 2]
        float[] widths = [0.0032, 0.0032, 0.0032, 0.0032, 0.0032, 0.0032, 0.0032, 0.0032, 0.0032, 0.0032, 0.0032, 0.0032, 0.0032, 0.0032, 0.0032, 0.0032] (interpolation = "vertex")
        point3f[] points = [
            (-0.025, 0.009, 0.060), (0.025, 0.009, 0.060),
            (-0.025, 0.011, 0.060), (0.025, 0.011, 0.060),
            (-0.025, 0.013, 0.060), (0.025, 0.013, 0.060),
            (-0.025, 0.015, 0.060), (0.025, 0.015, 0.060),
            (-0.025, 0.017, 0.060), (0.025, 0.017, 0.060),
            (-0.025, 0.019, 0.060), (0.025, 0.019, 0.060),
            (-0.025, 0.021, 0.060), (0.025, 0.021, 0.060),
            (-0.025, 0.023, 0.060), (0.025, 0.023, 0.060)
        ]
    }

    def Mesh "NearSolidWall" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_DarkOccluder>
        int[] faceVertexCounts = [4, 4]
        int[] faceVertexIndices = [0, 1, 2, 3, 4, 7, 6, 5]
        point3f[] points = [
            (0.035, 0.0030, 0.0075), (0.085, 0.0030, 0.0075), (0.085, 0.0100, 0.0075), (0.035, 0.0100, 0.0075),
            (0.035, 0.0030, 0.0085), (0.085, 0.0030, 0.0085), (0.085, 0.0100, 0.0085), (0.035, 0.0100, 0.0085)
        ]
        normal3f[] normals = [
            (0, 0, -1), (0, 0, -1), (0, 0, -1), (0, 0, -1),
            (0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)
        ] (interpolation = "vertex")
    }
}
)usda";
        }

        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 640u, 360u);

        Scene scene;
        usd_vk::SceneLoadOptions opts{};
        opts.curveMode = usd_vk::CurveTessellationMode::Ribbon;
        REQUIRE(scene.load(shadowSceneFile.string(), opts));
        REQUIRE(scene.findMeshByPath("/World/NearCurvesFence") != nullptr);
        REQUIRE(scene.findMeshByPath("/World/FarCurvesFence") != nullptr);

        h.renderer.setScene(&scene);
        h.camera.setFromPose(glm::vec3(-0.03f, 0.22f, -0.10f), glm::vec3(-0.03f, 0.0f, 0.001f),
                             glm::vec3(0.0f, 1.0f, 0.0f));
        h.activeFovY = 35.0f;
        h.activeNear = 0.005f;
        h.activeFar = 20.0f;
        h.renderer.setCameraLens(h.activeFovY, h.activeNear, h.activeFar);
        h.renderer.setDebugView(usd_vk::DebugView::DirectLighting);
        h.renderFrames(8, 0.0f);

        uint32_t w = 0u, hgt = 0u;
        std::vector<float> directHdr;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, directHdr));
        const glm::mat4 vp = h.currentViewProj(w, hgt);

        const ImageStats unoccluded = sampleWorldROI(directHdr, w, hgt, vp, glm::vec3(-0.12f, 0.0f, 0.001f), 6);
        const ImageStats nearCurveFloor = sampleWorldROI(directHdr, w, hgt, vp, glm::vec3(-0.06f, 0.0f, 0.001f), 6);
        const ImageStats farCurveFloor = sampleWorldROI(directHdr, w, hgt, vp, glm::vec3(0.00f, 0.0f, 0.001f), 6);
        const ImageStats nearSolidFloor = sampleWorldROI(directHdr, w, hgt, vp, glm::vec3(0.06f, 0.0f, 0.001f), 6);

        SPDLOG_INFO("Issue #5B-1 Shadow Threshold (Direct, rtActive={}): unoccluded={:.4f}, nearCurve(7mm)={:.4f}, "
                    "farCurve(60mm)={:.4f}, nearSolidMesh(7mm)={:.4f}",
                    h.renderer.isRayTracingActive(), unoccluded.meanLuminance, nearCurveFloor.meanLuminance,
                    farCurveFloor.meanLuminance, nearSolidFloor.meanLuminance);

        REQUIRE(unoccluded.nonFiniteCount == 0u);
        REQUIRE(nearCurveFloor.nonFiniteCount == 0u);
        REQUIRE(farCurveFloor.nonFiniteCount == 0u);
        REQUIRE(nearSolidFloor.nonFiniteCount == 0u);
        REQUIRE(unoccluded.meanLuminance > 0.15f);
        REQUIRE(h.renderer.isRayTracingActive());

        // Near floating BasisCurves (< 1.5 cm) MUST skip binary self-shadow acne!
        REQUIRE(nearCurveFloor.meanLuminance > unoccluded.meanLuminance * 0.85f);
        // Far macro BasisCurves (>= 1.5 cm) MUST cast real shadow!
        REQUIRE(farCurveFloor.meanLuminance < unoccluded.meanLuminance * 0.25f);
        // Near solid mesh (7 mm, non-curve) MUST preserve real solid contact shadow!
        REQUIRE(nearSolidFloor.meanLuminance < unoccluded.meanLuminance * 0.25f);

        // Also check Final view is finite and clean
        h.renderer.setDebugView(usd_vk::DebugView::Final);
        h.renderFrames(4, 0.0f);
        std::vector<float> finalHdr;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, finalHdr));
        REQUIRE(analyzeRect(finalHdr, w, hgt, 0, 0, w, hgt).nonFiniteCount == 0u);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}

// ============================================================================
// Issue #33 / #34 / #35 Studio-Grade Anti-Gaming GPU Regression Tests (22-25)
// ============================================================================

namespace {

struct MultiFrameRangeStats {
    float meanRange = 0.0f;
    float p95Range = 0.0f;
    float p99Range = 0.0f;
    float maxRange = 0.0f;
    uint32_t sampleCount = 0u;
};

MultiFrameRangeStats computeRgba8RangeROI(const std::vector<std::vector<uint8_t>>& frames, uint32_t w, uint32_t h,
                                          const glm::mat4& vp, const glm::vec3& worldPos, int halfRadiusPx) {
    MultiFrameRangeStats out{};
    if (frames.size() < 2u || w == 0u || h == 0u) {
        return out;
    }
    const glm::vec4 clip = vp * glm::vec4(worldPos, 1.0f);
    if (clip.w <= 1e-4f) {
        return out;
    }
    const glm::vec3 ndc = glm::vec3(clip) / clip.w;
    const int cx = static_cast<int>(std::lround((ndc.x * 0.5f + 0.5f) * static_cast<float>(w)));
    const int cy = static_cast<int>(std::lround((ndc.y * 0.5f + 0.5f) * static_cast<float>(h)));
    const uint32_t x0 = static_cast<uint32_t>(std::clamp(cx - halfRadiusPx, 0, static_cast<int>(w)));
    const uint32_t x1 = static_cast<uint32_t>(std::clamp(cx + halfRadiusPx + 1, 0, static_cast<int>(w)));
    const uint32_t y0 = static_cast<uint32_t>(std::clamp(cy - halfRadiusPx, 0, static_cast<int>(h)));
    const uint32_t y1 = static_cast<uint32_t>(std::clamp(cy + halfRadiusPx + 1, 0, static_cast<int>(h)));
    if (x1 <= x0 || y1 <= y0) {
        return out;
    }

    std::vector<float> ranges;
    ranges.reserve(static_cast<size_t>(x1 - x0) * static_cast<size_t>(y1 - y0));
    double sum = 0.0;
    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
            int mnR = 255, mxR = 0, mnG = 255, mxG = 0, mnB = 255, mxB = 0;
            for (const auto& f : frames) {
                mnR = std::min<int>(mnR, f[idx + 0u]);
                mxR = std::max<int>(mxR, f[idx + 0u]);
                mnG = std::min<int>(mnG, f[idx + 1u]);
                mxG = std::max<int>(mxG, f[idx + 1u]);
                mnB = std::min<int>(mnB, f[idx + 2u]);
                mxB = std::max<int>(mxB, f[idx + 2u]);
            }
            const float rng = static_cast<float>((mxR - mnR) + (mxG - mnG) + (mxB - mnB)) / 3.0f;
            ranges.push_back(rng);
            sum += rng;
        }
    }
    if (ranges.empty()) {
        return out;
    }
    std::sort(ranges.begin(), ranges.end());
    auto pct = [&](double p) {
        return ranges[std::min(ranges.size() - 1u, static_cast<size_t>(static_cast<double>(ranges.size()) * p))];
    };
    out.meanRange = static_cast<float>(sum / static_cast<double>(ranges.size()));
    out.p95Range = pct(0.95);
    out.p99Range = pct(0.99);
    out.maxRange = ranges.back();
    out.sampleCount = static_cast<uint32_t>(ranges.size());
    return out;
}

void writeVerticalStripeExr(const std::filesystem::path& outPath, int size = 64, int barWidth = 4) {
    const size_t dim = static_cast<size_t>(size);
    const size_t pixelCount = dim * dim;
    std::vector<float> pR(pixelCount, 0.0f);
    std::vector<float> pG(pixelCount, 0.0f);
    std::vector<float> pB(pixelCount, 0.0f);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const float v = (((x / barWidth) & 1) == 0) ? 0.94f : 0.03f;
            const size_t i = static_cast<size_t>(y) * dim + static_cast<size_t>(x);
            pR[i] = v;
            pG[i] = v;
            pB[i] = v;
        }
    }

    EXRHeader header{};
    InitEXRHeader(&header);
    EXRImage image{};
    InitEXRImage(&image);
    image.num_channels = 3;
    image.width = size;
    image.height = size;
    float* ptrs[3] = {pB.data(), pG.data(), pR.data()};
    image.images = reinterpret_cast<unsigned char**>(ptrs);

    header.num_channels = 3;
    header.channels = static_cast<EXRChannelInfo*>(std::calloc(3, sizeof(EXRChannelInfo)));
    header.pixel_types = static_cast<int*>(std::calloc(3, sizeof(int)));
    header.requested_pixel_types = static_cast<int*>(std::calloc(3, sizeof(int)));
    header.compression_type = TINYEXR_COMPRESSIONTYPE_ZIP;

    const char* names[3] = {"rgb.B", "rgb.G", "rgb.R"};
    for (int i = 0; i < 3; ++i) {
        std::snprintf(header.channels[i].name, sizeof(header.channels[i].name), "%s", names[i]);
        header.pixel_types[i] = TINYEXR_PIXELTYPE_FLOAT;
        header.requested_pixel_types[i] = TINYEXR_PIXELTYPE_HALF;
    }

    const char* err = nullptr;
    const int ret = SaveEXRImageToFile(&image, &header, outPath.string().c_str(), &err);
    if (err) {
        FreeEXRErrorMessage(err);
    }
    std::free(header.channels);
    std::free(header.pixel_types);
    std::free(header.requested_pixel_types);
    REQUIRE(ret == TINYEXR_SUCCESS);
}

bool isPrimaryOrangePx(const std::vector<uint8_t>& rgba, size_t idx) {
    return rgba[idx + 0u] > 210u && rgba[idx + 1u] > 85u && rgba[idx + 1u] < 175u && rgba[idx + 2u] < 75u;
}

bool isSecondaryCyanPx(const std::vector<uint8_t>& rgba, size_t idx) {
    return rgba[idx + 0u] < 110u && rgba[idx + 1u] > 150u && rgba[idx + 2u] > 210u;
}

} // namespace

TEST_CASE("Test 22 (Issue #33A): Multi-light (>6) glossy metal, satin non-metal & clearcoat 16-frame stability and "
          "non-darkening under TAAU 0.67x",
          "[lumen_gi][stability][issue33][VulkanGPUTests]") {
    ScopedTempDir tmp("issue33a_multilight");
    const std::filesystem::path sceneFile = tmp.dir / "multilight_glossy.usda";
    {
        std::ofstream ofs(sceneFile);
        REQUIRE(ofs.good());
        // 10 lights (1 DistantLight + 9 RectLights) trigger the >6 multi-light deterministic+RIS+VNDF-MIS path!
        ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_GlossyMetal" {
            token outputs:surface.connect = </World/Looks/Mat_GlossyMetal/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.85, 0.78, 0.70)
                float inputs:metallic = 0.95
                float inputs:roughness = 0.22
                token outputs:surface
            }
        }
        def Material "Mat_SatinNonMetal" {
            token outputs:surface.connect = </World/Looks/Mat_SatinNonMetal/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.55, 0.58, 0.62)
                float inputs:metallic = 0.0
                float inputs:roughness = 0.28
                token outputs:surface
            }
        }
        def Material "Mat_Clearcoat" {
            token outputs:surface.connect = </World/Looks/Mat_Clearcoat/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.20, 0.42, 0.75)
                float inputs:metallic = 0.0
                float inputs:roughness = 0.45
                float inputs:clearcoat = 0.85
                float inputs:clearcoatRoughness = 0.12
                token outputs:surface
            }
        }
        def Material "Mat_RoomWall" {
            token outputs:surface.connect = </World/Looks/Mat_RoomWall/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.45, 0.44, 0.42)
                float inputs:roughness = 0.80
                token outputs:surface
            }
        }
    }

    def DistantLight "KeySun" {
        color3f inputs:color = (1.0, 0.96, 0.90)
        float inputs:intensity = 1.8
        bool inputs:normalize = true
        float3 xformOp:rotateXYZ = (-35, 20, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }
)usda";
        struct LightSpec {
            float r, g, b, intensity, w, h, x, y, z, rx, ry;
        };
        const std::array<LightSpec, 9> kLocalLights = {{
            {1.0f, 0.92f, 0.82f, 18.0f, 0.8f, 0.8f, -2.2f, 2.0f, 2.2f, -35.0f, -30.0f},
            {0.85f, 0.94f, 1.0f, 16.0f, 0.9f, 0.7f, 0.0f, 2.4f, 2.4f, -40.0f, 0.0f},
            {1.0f, 0.86f, 0.76f, 15.0f, 0.8f, 0.8f, 2.2f, 2.0f, 2.2f, -35.0f, 30.0f},
            {0.95f, 1.0f, 0.90f, 9.0f, 0.6f, 0.6f, -2.6f, 0.6f, 1.8f, -10.0f, -45.0f},
            {0.90f, 0.92f, 1.0f, 8.0f, 0.6f, 0.6f, 2.6f, 0.6f, 1.8f, -10.0f, 45.0f},
            {1.0f, 0.95f, 0.88f, 6.0f, 0.5f, 0.5f, -1.1f, 1.6f, 2.8f, -25.0f, -15.0f},
            {0.88f, 0.96f, 1.0f, 6.0f, 0.5f, 0.5f, 1.1f, 1.6f, 2.8f, -25.0f, 15.0f},
            {1.0f, 0.90f, 0.85f, 5.0f, 0.5f, 0.5f, -0.6f, 0.4f, 2.5f, 5.0f, -10.0f},
            {0.92f, 0.95f, 1.0f, 5.0f, 0.5f, 0.5f, 0.6f, 0.4f, 2.5f, 5.0f, 10.0f},
        }};
        for (size_t i = 0; i < kLocalLights.size(); ++i) {
            const auto& l = kLocalLights[i];
            ofs << "    def RectLight \"L" << i << "\" {\n"
                << "        color3f inputs:color = (" << l.r << ", " << l.g << ", " << l.b << ")\n"
                << "        float inputs:intensity = " << l.intensity << "\n"
                << "        float inputs:width = " << l.w << "\n"
                << "        float inputs:height = " << l.h << "\n"
                << "        double3 xformOp:translate = (" << l.x << ", " << l.y << ", " << l.z << ")\n"
                << "        float3 xformOp:rotateXYZ = (" << l.rx << ", " << l.ry << ", 0)\n"
                << "        uniform token[] xformOpOrder = [\"xformOp:translate\", \"xformOp:rotateXYZ\"]\n"
                << "    }\n";
        }
        ofs << R"usda(

    def Mesh "BackWall" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_RoomWall>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-5, -2, -1.2), (5, -2, -1.2), (5, 3, -1.2), (-5, 3, -1.2)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
    def Mesh "MetalPlate" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_GlossyMetal>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1.9, -0.55, 0.0), (-0.75, -0.55, 0.0), (-0.75, 0.55, 0.0), (-1.9, 0.55, 0.0)]
        normal3f[] normals = [(0, 0.15, 0.988), (0, 0.15, 0.988), (0, 0.15, 0.988), (0, 0.15, 0.988)] (interpolation = "vertex")
    }
    def Mesh "SatinPlate" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_SatinNonMetal>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-0.55, -0.55, 0.0), (0.55, -0.55, 0.0), (0.55, 0.55, 0.0), (-0.55, 0.55, 0.0)]
        normal3f[] normals = [(0, 0.15, 0.988), (0, 0.15, 0.988), (0, 0.15, 0.988), (0, 0.15, 0.988)] (interpolation = "vertex")
    }
    def Mesh "CoatPlate" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Clearcoat>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(0.75, -0.55, 0.0), (1.9, -0.55, 0.0), (1.9, 0.55, 0.0), (0.75, 0.55, 0.0)]
        normal3f[] normals = [(0, 0.15, 0.988), (0, 0.15, 0.988), (0, 0.15, 0.988), (0, 0.15, 0.988)] (interpolation = "vertex")
    }
}
)usda";
    }

    HeadlessHarness h;
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);

    Scene scene;
    REQUIRE(scene.load(sceneFile.string()));
    REQUIRE(scene.getLights().size() == 10u);

    h.renderer.setScene(&scene);
    h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 3.8f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    h.activeFovY = 45.0f;
    h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);
    h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::BuiltinTAAU, 0.67f, 0.25f, true});
    h.renderer.setDebugView(usd_vk::DebugView::Final);
    h.renderer.resetTemporalHistory();

    // Converge over 24 frames, then measure 16 consecutive frames across a full 16-phase Halton cycle
    h.renderFrames(24, 0.0f);

    uint32_t w = 0u, hgt = 0u;
    std::vector<float> hdr;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdr));
    const glm::mat4 vp = h.currentViewProj(w, hgt);

    const ImageStats metalHdr = sampleWorldROI(hdr, w, hgt, vp, glm::vec3(-1.32f, 0.0f, 0.0f), 10);
    const ImageStats satinHdr = sampleWorldROI(hdr, w, hgt, vp, glm::vec3(0.0f, 0.0f, 0.0f), 10);
    const ImageStats coatHdr = sampleWorldROI(hdr, w, hgt, vp, glm::vec3(1.32f, 0.0f, 0.0f), 10);
    REQUIRE(metalHdr.nonFiniteCount == 0u);
    REQUIRE(satinHdr.nonFiniteCount == 0u);
    REQUIRE(coatHdr.nonFiniteCount == 0u);

    // Anti-gaming non-darkening check: glossy metal, satin non-metal & clearcoat must stay properly lit!
    REQUIRE(metalHdr.meanLuminance > 0.10f);
    REQUIRE(satinHdr.meanLuminance > 0.12f);
    REQUIRE(coatHdr.meanLuminance > 0.08f);

    std::vector<std::vector<uint8_t>> seq;
    seq.reserve(16u);
    for (int f = 0; f < 16; ++f) {
        h.renderer.render(h.context, 0.0f);
        h.context.waitIdle();
        std::vector<uint8_t> rgba;
        REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, rgba));
        seq.push_back(std::move(rgba));
    }

    const MultiFrameRangeStats metalRng = computeRgba8RangeROI(seq, w, hgt, vp, glm::vec3(-1.32f, 0.0f, 0.0f), 10);
    const MultiFrameRangeStats satinRng = computeRgba8RangeROI(seq, w, hgt, vp, glm::vec3(0.0f, 0.0f, 0.0f), 10);
    const MultiFrameRangeStats coatRng = computeRgba8RangeROI(seq, w, hgt, vp, glm::vec3(1.32f, 0.0f, 0.0f), 10);
    SPDLOG_INFO("Test 22 (Issue #33A 10-light TAAU 0.67x, rtActive={}): metal(mean={:.2f},p95={:.2f},lum={:.3f}) "
                "satin(mean={:.2f},p95={:.2f},lum={:.3f}) coat(mean={:.2f},p95={:.2f},lum={:.3f})",
                h.renderer.isRayTracingActive(), metalRng.meanRange, metalRng.p95Range, metalHdr.meanLuminance,
                satinRng.meanRange, satinRng.p95Range, satinHdr.meanLuminance, coatRng.meanRange, coatRng.p95Range,
                coatHdr.meanLuminance);

    REQUIRE(metalRng.sampleCount > 100u);
    REQUIRE(satinRng.sampleCount > 100u);
    REQUIRE(coatRng.sampleCount > 100u);
    CHECK(metalRng.meanRange < 2.5f);
    CHECK(metalRng.p95Range < 6.0f);
    CHECK(satinRng.meanRange < 2.5f);
    CHECK(satinRng.p95Range < 6.0f);
    CHECK(coatRng.meanRange < 2.5f);
    CHECK(coatRng.p95Range < 6.0f);
    REQUIRE(h.context.getValidationErrorCount() == 0u);
}

TEST_CASE("Test 23 (Issue #33B): Zero-reset dynamic light responsiveness on static motionPx==0 receiver (Native & "
          "TAAU 0.67x)",
          "[lumen_gi][responsiveness][issue33][VulkanGPUTests]") {
    ScopedTempDir tmp("issue33b_dynamic_light");
    const std::filesystem::path sceneFile = tmp.dir / "moving_light_static_wall.usda";
    {
        std::ofstream ofs(sceneFile);
        REQUIRE(ofs.good());
        ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
    startTimeCode = 1
    endTimeCode = 2
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_StaticWall" {
            token outputs:surface.connect = </World/Looks/Mat_StaticWall/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.75, 0.75, 0.75)
                float inputs:roughness = 0.55
                token outputs:surface
            }
        }
    }

    def RectLight "FillLight" {
        color3f inputs:color = (1.0, 1.0, 1.0)
        float inputs:intensity = 1.5
        float inputs:width = 2.0
        float inputs:height = 2.0
        double3 xformOp:translate = (0.0, 0.0, 4.0)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }

    def RectLight "MovingSpot" {
        color3f inputs:color = (1.0, 0.85, 0.45)
        float inputs:intensity = 45.0
        float inputs:width = 0.6
        float inputs:height = 0.6
        double3 xformOp:translate.timeSamples = {
            1: (-5.5, 0.0, 1.2),
            2: ( 0.0, 0.0, 1.2),
        }
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }

    def Mesh "StaticReceiverWall" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_StaticWall>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-3.0, -2.0, 0.0), (3.0, -2.0, 0.0), (3.0, 2.0, 0.0), (-3.0, 2.0, 0.0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
}
)usda";
    }

    for (bool useTaau : {false, true}) {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);

        Scene scene;
        REQUIRE(scene.load(sceneFile.string()));
        (void)scene.updateAnimationAtTimeCode(1.0);

        h.renderer.setScene(&scene);
        h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 3.5f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        h.activeFovY = 45.0f;
        h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);
        h.renderer.setUpscalerConfig(
            useTaau ? usd_vk::UpscalerConfig{usd_vk::UpscalerBackend::BuiltinTAAU, 0.67f, 0.25f, true}
                    : usd_vk::UpscalerConfig{usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true});
        h.renderer.setDebugView(usd_vk::DebugView::Final);
        h.renderer.resetTemporalHistory();
        h.renderFrames(32, 0.0f);

        uint32_t w = 0u, hgt = 0u;
        std::vector<float> hdrBefore;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrBefore));
        const glm::mat4 vp = h.currentViewProj(w, hgt);
        const ImageStats before = sampleWorldROI(hdrBefore, w, hgt, vp, glm::vec3(0.0f, 0.0f, 0.0f), 16);
        REQUIRE(before.nonFiniteCount == 0u);

        // Move the bright RectLight directly onto the static wall WITHOUT calling resetTemporalHistory()!
        REQUIRE(scene.updateAnimationAtTimeCode(2.0));
        h.renderFrames(16, 0.04f);

        std::vector<float> hdrAfter16;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrAfter16));
        const ImageStats after16 = sampleWorldROI(hdrAfter16, w, hgt, vp, glm::vec3(0.0f, 0.0f, 0.0f), 16);
        REQUIRE(after16.nonFiniteCount == 0u);

        // Ground truth at frame 2 with a clean reset
        h.renderer.resetTemporalHistory();
        h.renderFrames(24, 0.04f);
        std::vector<float> hdrTruth;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrTruth));
        const ImageStats truth = sampleWorldROI(hdrTruth, w, hgt, vp, glm::vec3(0.0f, 0.0f, 0.0f), 16);
        REQUIRE(truth.nonFiniteCount == 0u);

        // Verify the static wall truly had zero motion vectors!
        h.renderer.setDebugView(usd_vk::DebugView::MotionVectors);
        h.renderFrames(2, 0.04f);
        std::vector<float> motHdr;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, motHdr));
        const ImageStats mot = sampleWorldROI(motHdr, w, hgt, vp, glm::vec3(0.0f, 0.0f, 0.0f), 16);
        REQUIRE(mot.maxVal.r < 1e-3f);
        REQUIRE(mot.maxVal.g < 1e-3f);

        const float deltaTruth = truth.meanLuminance - before.meanLuminance;
        const float delta16 = after16.meanLuminance - before.meanLuminance;
        const float convFrac = (deltaTruth > 1e-4f) ? (delta16 / deltaTruth) : 0.0f;
        SPDLOG_INFO("Test 23 (Issue #33B useTaau={}): before={:.4f}, after16(no-reset)={:.4f}, truth={:.4f}, "
                    "convergence={:.1f}%",
                    useTaau, before.meanLuminance, after16.meanLuminance, truth.meanLuminance, convFrac * 100.0f);

        REQUIRE(deltaTruth > 0.25f);
        CHECK(convFrac >= 0.75f);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}

TEST_CASE("Test 24 (Issue #34): Sub-pixel BasisCurves fur stability, flat high-contrast stripe sharpness, Native "
          "coverage parity & motion recovery under TAAU 0.67x",
          "[lumen_gi][curves][taau][issue34][VulkanGPUTests]") {
    ScopedTempDir tmp("issue34_curves_taau");
    const std::filesystem::path stripeTex = tmp.dir / "stripes.exr";
    writeVerticalStripeExr(stripeTex, 64, 4);

    const std::filesystem::path sceneFile = tmp.dir / "fur_and_stripes.usda";
    {
        std::ofstream ofs(sceneFile);
        REQUIRE(ofs.good());
        ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
    startTimeCode = 1
    endTimeCode = 2
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_Fur" {
            token outputs:surface.connect = </World/Looks/Mat_Fur/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.90, 0.88, 0.84)
                float inputs:roughness = 0.65
                token outputs:surface
            }
        }
        def Material "Mat_Backer" {
            token outputs:surface.connect = </World/Looks/Mat_Backer/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.12, 0.14, 0.18)
                float inputs:roughness = 0.85
                token outputs:surface
            }
        }
        def Material "Mat_Stripes" {
            token outputs:surface.connect = </World/Looks/Mat_Stripes/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor.connect = </World/Looks/Mat_Stripes/Tex.outputs:rgb>
                float inputs:roughness = 0.85
                token outputs:surface
            }
            def Shader "Tex" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./stripes.exr@
                float2 inputs:st.connect = </World/Looks/Mat_Stripes/ST.outputs:result>
                float3 outputs:rgb
            }
            def Shader "ST" {
                uniform token info:id = "UsdPrimvarReader_float2"
                token inputs:varname = "st"
                float2 outputs:result
            }
        }
        def Material "Mat_Mover" {
            token outputs:surface.connect = </World/Looks/Mat_Mover/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.95, 0.25, 0.10)
                float inputs:roughness = 0.60
                token outputs:surface
            }
        }
    }

    def DistantLight "KeySun" {
        color3f inputs:color = (1.0, 1.0, 1.0)
        float inputs:intensity = 3.2
        bool inputs:normalize = true
        float3 xformOp:rotateXYZ = (-20, 15, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }

    def Mesh "DarkBacker" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Backer>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-2.5, -1.5, -0.02), (2.5, -1.5, -0.02), (2.5, 1.5, -0.02), (-2.5, 1.5, -0.02)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }

    def Mesh "StripeQuad" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Stripes>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(0.35, -0.55, 0.0), (1.45, -0.55, 0.0), (1.45, 0.55, 0.0), (0.35, 0.55, 0.0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
        texCoord2f[] primvars:st = [(0, 0), (1, 0), (1, 1), (0, 1)] (interpolation = "vertex")
    }

    def Mesh "MovingOccluder" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Mover>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-0.22, -0.22, 0.05), (0.22, -0.22, 0.05), (0.22, 0.22, 0.05), (-0.22, 0.22, 0.05)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
        double3 xformOp:translate.timeSamples = {
            1: (0.0, 0.0, 0.0),
            2: (0.0, 2.2, 0.0),
        }
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }

    def BasisCurves "SubPixelFurPatch" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Fur>
        uniform token type = "linear"
)usda";
        // Emit 64 dense, organically-phased sub-pixel fur strands across x in [-1.42, -0.38], y in [-0.52, +0.52].
        // Mean spacing (~1.12 Native px / ~0.75 render px) + deterministic golden-ratio phase offset & slant
        // avoids integer-grid moire beats at both Native 1.0x and 0.67x while width 0.006 m stays strictly
        // sub-pixel (~0.41 Native px, ~0.27 render px at 320x180).
        constexpr int kStrandCount = 64;
        ofs << "        int[] curveVertexCounts = [";
        for (int i = 0; i < kStrandCount; ++i) {
            ofs << (i > 0 ? ", " : "") << "2";
        }
        ofs << "]\n        float[] widths = [";
        for (int i = 0; i < kStrandCount * 2; ++i) {
            ofs << (i > 0 ? ", " : "") << "0.006";
        }
        ofs << "] (interpolation = \"vertex\")\n        point3f[] points = [\n";
        for (int i = 0; i < kStrandCount; ++i) {
            const float baseX = -1.42f + static_cast<float>(i) * (1.04f / static_cast<float>(kStrandCount - 1));
            const float jitter = (std::fmod(static_cast<float>(i) * 0.6180339f, 1.0f) - 0.5f) * 0.007f;
            const float slant = 0.048f + 0.014f * static_cast<float>((i * 5) % 3 - 1);
            ofs << "            (" << (baseX + jitter) << ", -0.52, 0.0), (" << (baseX + jitter + slant)
                << ", 0.52, 0.0)" << (i + 1 < kStrandCount ? ",\n" : "\n");
        }
        ofs << "        ]\n    }\n}\n";
    }

    HeadlessHarness h;
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);

    Scene scene;
    usd_vk::SceneLoadOptions opts{};
    opts.curveMode = usd_vk::CurveTessellationMode::Ribbon;
    REQUIRE(scene.load(sceneFile.string(), opts));
    (void)scene.updateAnimationAtTimeCode(1.0);

    h.renderer.setScene(&scene);
    h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 3.2f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    h.activeFovY = 45.0f;
    h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);
    h.renderer.setDebugView(usd_vk::DebugView::Final);

    // 1. Measure Native 1.0x fur luminance reference for coverage parity
    h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true});
    h.renderer.resetTemporalHistory();
    h.renderFrames(16, 0.0f);

    uint32_t w = 0u, hgt = 0u;
    std::vector<float> nativeHdr;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, nativeHdr));
    const glm::mat4 vp = h.currentViewProj(w, hgt);
    const ImageStats nativeFur = sampleWorldROI(nativeHdr, w, hgt, vp, glm::vec3(-0.90f, 0.0f, 0.0f), 14);
    REQUIRE(nativeFur.nonFiniteCount == 0u);
    REQUIRE(nativeFur.meanLuminance > 0.08f);

    // 2. Switch to BuiltinTAAU 0.67x, warm up 24 frames, and capture 16 consecutive frames
    h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::BuiltinTAAU, 0.67f, 0.25f, true});
    h.renderer.resetTemporalHistory();
    h.renderFrames(24, 0.0f);

    std::vector<float> taauHdr;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, taauHdr));
    const ImageStats taauFur = sampleWorldROI(taauHdr, w, hgt, vp, glm::vec3(-0.90f, 0.0f, 0.0f), 14);
    REQUIRE(taauFur.nonFiniteCount == 0u);

    // Coverage parity: 0.67x must neither vanish nor bloat into a solid opaque slab relative to Native 1.0x
    const float furParityRatio = taauFur.meanLuminance / std::max(nativeFur.meanLuminance, 1e-4f);
    CHECK(furParityRatio > 0.65f);
    CHECK(furParityRatio < 1.55f);

    // Anti-gaming sharpness check: vertical stripes on flat matte quad must stay high-contrast under TAAU 0.67x!
    const glm::vec4 stripeClip = vp * glm::vec4(0.90f, 0.0f, 0.0f, 1.0f);
    const int scx =
        static_cast<int>(std::lround(((stripeClip.x / stripeClip.w) * 0.5f + 0.5f) * static_cast<float>(w)));
    const int scy =
        static_cast<int>(std::lround(((stripeClip.y / stripeClip.w) * 0.5f + 0.5f) * static_cast<float>(hgt)));
    float minStripeL = 1e9f, maxStripeL = 0.0f;
    for (int dx = -12; dx <= 12; ++dx) {
        const uint32_t sx = static_cast<uint32_t>(std::clamp(scx + dx, 0, static_cast<int>(w) - 1));
        const uint32_t sy = static_cast<uint32_t>(std::clamp(scy, 0, static_cast<int>(hgt) - 1));
        const size_t idx = (static_cast<size_t>(sy) * w + sx) * 4u;
        const float l = luminance(glm::vec3(taauHdr[idx], taauHdr[idx + 1u], taauHdr[idx + 2u]));
        minStripeL = std::min(minStripeL, l);
        maxStripeL = std::max(maxStripeL, l);
    }
    const float michelsonContrast = (maxStripeL - minStripeL) / std::max(maxStripeL + minStripeL, 1e-4f);
    CHECK(michelsonContrast > 0.45f);

    std::vector<std::vector<uint8_t>> seq;
    seq.reserve(16u);
    for (int f = 0; f < 16; ++f) {
        h.renderer.render(h.context, 0.0f);
        h.context.waitIdle();
        std::vector<uint8_t> rgba;
        REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, rgba));
        seq.push_back(std::move(rgba));
    }
    const MultiFrameRangeStats furRng = computeRgba8RangeROI(seq, w, hgt, vp, glm::vec3(-0.90f, 0.0f, 0.0f), 14);
    REQUIRE(furRng.sampleCount > 100u);
    CHECK(furRng.meanRange < 4.5f);
    CHECK(furRng.p95Range < 12.0f);

    // 3. Motion recovery: move MovingOccluder away from center WITHOUT resetting temporal history!
    const ImageStats moverBefore = sampleWorldROI(taauHdr, w, hgt, vp, glm::vec3(0.0f, 0.0f, 0.0f), 6);
    REQUIRE(moverBefore.mean.r > moverBefore.mean.b * 2.0f); // Red occluder occupies center

    REQUIRE(scene.updateAnimationAtTimeCode(2.0));
    h.renderFrames(12, 0.04f);
    std::vector<float> vacatedHdr;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, vacatedHdr));
    const ImageStats vacatedCenter = sampleWorldROI(vacatedHdr, w, hgt, vp, glm::vec3(0.0f, 0.0f, 0.0f), 6);
    REQUIRE(vacatedCenter.nonFiniteCount == 0u);
    // Red ghost must be completely cleared (vacated DarkBacker is cool grey-blue!)
    CHECK(vacatedCenter.mean.r < moverBefore.mean.r * 0.45f);

    SPDLOG_INFO("Test 24 (Issue #34): furRng(mean={:.2f},p95={:.2f}), nativeLum={:.3f}, taauLum={:.3f}, "
                "parity={:.2f}, stripeContrast={:.3f}, moverR={:.3f}->vacatedR={:.3f}",
                furRng.meanRange, furRng.p95Range, nativeFur.meanLuminance, taauFur.meanLuminance, furParityRatio,
                michelsonContrast, moverBefore.mean.r, vacatedCenter.mean.r);
    REQUIRE(h.context.getValidationErrorCount() == 0u);
}

TEST_CASE("Test 25 (Issue #35): TAAU 0.67x zero-crawl selection outline stability, 1-px thin rod survival, "
          "primary-over-secondary border, instant reset, 0.0 HDR diff & VMA leak check",
          "[lumen_gi][selection][highlight][issue35][VulkanGPUTests]") {
    ScopedTempDir tmp("issue35_selection_taau");
    const std::filesystem::path sceneFile = tmp.dir / "selection_crawl_scene.usda";
    {
        std::ofstream ofs(sceneFile);
        REQUIRE(ofs.good());
        ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_Neutral" {
            token outputs:surface.connect = </World/Looks/Mat_Neutral/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.18, 0.20, 0.22)
                float inputs:roughness = 0.80
                token outputs:surface
            }
        }
        def Material "Mat_Object" {
            token outputs:surface.connect = </World/Looks/Mat_Object/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.30, 0.32, 0.35)
                float inputs:roughness = 0.70
                token outputs:surface
            }
        }
    }

    def Mesh "BackWall" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Neutral>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-5, -3, -0.5), (5, -3, -0.5), (5, 3, -0.5), (-5, 3, -0.5)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
    def Mesh "PrimaryBox" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Object>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1.35, -0.55, 0.0), (-0.25, -0.55, 0.0), (-0.25, 0.55, 0.0), (-1.35, 0.55, 0.0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
    def Mesh "SecondaryBox" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Object>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-0.25, -0.55, -0.02), (0.85, -0.55, -0.02), (0.85, 0.55, -0.02), (-0.25, 0.55, -0.02)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
    def Mesh "ThinRod" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Object>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        // ~1.0-1.2 display px wide at 640x360, camera z=3.4, fov 45 (worldPx ~ 0.0078 m -> width 0.010 m)
        point3f[] points = [(1.35, -0.60, 0.0), (1.36, -0.60, 0.0), (1.36, 0.60, 0.0), (1.35, 0.60, 0.0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
}
)usda";
    }

    HeadlessHarness h;
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 640u, 360u);

    const uint64_t vmaBefore = h.context.getVmaAllocatedBytes();
    Scene scene;
    REQUIRE(scene.load(sceneFile.string()));
    h.renderer.setScene(&scene);
    h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 3.4f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    h.activeFovY = 45.0f;
    h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);
    h.renderer.setDebugView(usd_vk::DebugView::Albedo);
    h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::BuiltinTAAU, 0.67f, 0.25f, true});
    h.renderer.resetTemporalHistory();
    h.renderFrames(16, 0.0f);

    uint32_t w = 0u, hgt = 0u;
    std::vector<float> hdrUnselected;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrUnselected));

    // 1. PrimaryBox (primary orange) + SecondaryBox (secondary cyan) across 16 Halton frames under TAAU 0.67x
    //    Reset history after the exact 16-frame multiple so both runs trace identical Halton phases 1..16!
    usd_vk::SelectionSet sel;
    sel.add("/World/SecondaryBox");
    sel.add("/World/PrimaryBox");
    h.renderer.setSelection(sel);
    h.renderer.resetTemporalHistory();
    h.renderFrames(16, 0.0f);

    // Exact 0.0 linear HDR contamination check (even with SelectionMaskTAAU active!)
    std::vector<float> hdrSelected;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrSelected));
    REQUIRE(hdrSelected.size() == hdrUnselected.size());
    float maxHdrDiff = 0.0f;
    for (size_t i = 0; i < hdrSelected.size(); ++i) {
        maxHdrDiff = std::max(maxHdrDiff, std::abs(hdrSelected[i] - hdrUnselected[i]));
    }
    REQUIRE(maxHdrDiff == 0.0f);

    // Capture 16 consecutive composite frames covering a full 16-phase Halton jitter cycle
    const size_t pxCount = static_cast<size_t>(w) * hgt;
    std::vector<uint8_t> everOrange(pxCount, 0u);
    std::vector<uint8_t> alwaysOrange(pxCount, 1u);
    uint32_t minOrangeCount = UINT32_MAX;
    uint32_t minCyanCount = UINT32_MAX;
    uint32_t seamOrangePx = 0u;
    uint32_t seamCyanPx = 0u;

    const glm::mat4 vp = h.currentViewProj(w, hgt);
    const glm::vec4 seamClip = vp * glm::vec4(-0.25f, 0.0f, 0.0f, 1.0f);
    const int seamX = static_cast<int>(std::lround(((seamClip.x / seamClip.w) * 0.5f + 0.5f) * static_cast<float>(w)));
    const int seamY =
        static_cast<int>(std::lround(((seamClip.y / seamClip.w) * 0.5f + 0.5f) * static_cast<float>(hgt)));

    for (int f = 0; f < 16; ++f) {
        h.renderer.render(h.context, 0.0f);
        h.context.waitIdle();
        std::vector<uint8_t> comp;
        REQUIRE(h.renderer.captureCompositeRGBA8(h.context, w, hgt, comp));

        uint32_t oCount = 0u, cCount = 0u;
        for (size_t p = 0; p < pxCount; ++p) {
            const bool isO = isPrimaryOrangePx(comp, p * 4u);
            const bool isC = isSecondaryCyanPx(comp, p * 4u);
            if (isO) {
                ++oCount;
                everOrange[p] = 1u;
            } else {
                alwaysOrange[p] = 0u;
            }
            if (isC) {
                ++cCount;
            }
        }
        minOrangeCount = std::min(minOrangeCount, oCount);
        minCyanCount = std::min(minCyanCount, cCount);

        if (f == 0) {
            for (int y = std::max(0, seamY - 40); y <= std::min(static_cast<int>(hgt) - 1, seamY + 40); ++y) {
                for (int x = std::max(0, seamX - 4); x <= std::min(static_cast<int>(w) - 1, seamX + 4); ++x) {
                    const size_t idx = (static_cast<size_t>(y) * w + static_cast<size_t>(x)) * 4u;
                    if (isPrimaryOrangePx(comp, idx))
                        ++seamOrangePx;
                    if (isSecondaryCyanPx(comp, idx))
                        ++seamCyanPx;
                }
            }
        }
    }

    uint32_t everCount = 0u, flipCount = 0u;
    for (size_t p = 0; p < pxCount; ++p) {
        if (everOrange[p]) {
            ++everCount;
            if (!alwaysOrange[p]) {
                ++flipCount;
            }
        }
    }
    const float flipFrac = (everCount > 0u) ? (static_cast<float>(flipCount) / static_cast<float>(everCount)) : 1.0f;
    SPDLOG_INFO("Test 25 (Issue #35 TAAU 0.67x): minOrange={}, minCyan={}, ever={}, flips={} ({:.1f}%), "
                "seamOrange={}, seamCyan={}",
                minOrangeCount, minCyanCount, everCount, flipCount, flipFrac * 100.0f, seamOrangePx, seamCyanPx);

    REQUIRE(minOrangeCount > 150u);
    REQUIRE(minCyanCount > 100u);
    // Zero-crawl guarantee: < 12% of outline pixels may flip orange ON/OFF across a full 16-phase Halton cycle
    CHECK(flipFrac < 0.12f);
    // Primary orange strictly wins over secondary cyan on the shared interior border!
    CHECK(seamOrangePx > 60u);
    CHECK(seamOrangePx > seamCyanPx * 3u);

    // 2. Instant selection-change reset (0-frame ghost outline): switch from PrimaryBox -> SecondaryBox!
    usd_vk::SelectionSet selOnlySec;
    selOnlySec.setSingle("/World/SecondaryBox");
    h.renderer.setSelection(selOnlySec);
    h.renderFrames(1, 0.0f);

    std::vector<uint8_t> compSwitched;
    REQUIRE(h.renderer.captureCompositeRGBA8(h.context, w, hgt, compSwitched));
    const glm::vec4 leftEdgeClip = vp * glm::vec4(-1.35f, 0.0f, 0.0f, 1.0f);
    const int leftEdgeX =
        static_cast<int>(std::lround(((leftEdgeClip.x / leftEdgeClip.w) * 0.5f + 0.5f) * static_cast<float>(w)));
    uint32_t ghostOrangeOnOldBox = 0u;
    for (int y = std::max(0, seamY - 40); y <= std::min(static_cast<int>(hgt) - 1, seamY + 40); ++y) {
        for (int x = std::max(0, leftEdgeX - 6); x <= std::min(static_cast<int>(w) - 1, leftEdgeX + 6); ++x) {
            if (isPrimaryOrangePx(compSwitched, (static_cast<size_t>(y) * w + static_cast<size_t>(x)) * 4u)) {
                ++ghostOrangeOnOldBox;
            }
        }
    }
    REQUIRE(ghostOrangeOnOldBox == 0u);

    // 3. 1-px thin rod survival across all 16 Halton frames
    usd_vk::SelectionSet selRod;
    selRod.setSingle("/World/ThinRod");
    h.renderer.setSelection(selRod);
    h.renderFrames(16, 0.0f);
    uint32_t minRodOrange = UINT32_MAX;
    for (int f = 0; f < 16; ++f) {
        h.renderer.render(h.context, 0.0f);
        h.context.waitIdle();
        std::vector<uint8_t> compRod;
        REQUIRE(h.renderer.captureCompositeRGBA8(h.context, w, hgt, compRod));
        uint32_t rodOrange = 0u;
        for (size_t p = 0; p < pxCount; ++p) {
            if (isPrimaryOrangePx(compRod, p * 4u)) {
                ++rodOrange;
            }
        }
        minRodOrange = std::min(minRodOrange, rodOrange);
    }
    SPDLOG_INFO("Test 25 (Issue #35 ThinRod 1-px survival): minOrangeAcross16Frames={}", minRodOrange);
    REQUIRE(minRodOrange >= 30u);

    // 4. GPU pass timing budget & idle skip (0.00 ms when selection cleared)
    if (h.renderer.isGpuProfilerSupported()) {
        double bestMaskMs = 1e9;
        double bestHlMs = 1e9;
        bool sawMask = false;
        bool sawHl = false;
        for (int iter = 0; iter < 6; ++iter) {
            h.renderer.render(h.context, 0.0f);
            for (const auto& t : h.renderer.getGpuPassTimings()) {
                if (t.name == "SelectionMaskTAAU") {
                    sawMask = true;
                    bestMaskMs = std::min(bestMaskMs, t.durationMs);
                }
                if (t.name == "SelectionHighlight") {
                    sawHl = true;
                    bestHlMs = std::min(bestHlMs, t.durationMs);
                }
            }
        }
        h.context.waitIdle();
        SPDLOG_INFO(
            "Test 25 GPU Timings (640x360 TAAU 0.67x): SelectionMaskTAAU={:.4f} ms, SelectionHighlight={:.4f} ms",
            bestMaskMs, bestHlMs);
        REQUIRE(sawMask);
        REQUIRE(sawHl);
        CHECK((bestMaskMs + bestHlMs) < 0.25);

        // Clearing selection MUST skip SelectionMaskTAAU completely!
        h.renderer.setSelection(usd_vk::SelectionSet{});
        for (int iter = 0; iter < 4; ++iter) {
            h.renderer.render(h.context, 0.0f);
        }
        h.context.waitIdle();
        bool sawIdleMask = false;
        for (const auto& t : h.renderer.getGpuPassTimings()) {
            if (t.name == "SelectionMaskTAAU") {
                sawIdleMask = true;
            }
        }
        REQUIRE_FALSE(sawIdleMask);
    } else {
        CHECK(h.renderer.getGpuPassTimings().empty());
    }

    // 5. Resize & TAAU toggle cleanup leaves zero VMA leaks and zero validation errors
    h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::BuiltinTAAU, 0.50f, 0.25f, true});
    h.renderFrames(2, 0.0f);
    h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true});
    h.renderFrames(2, 0.0f);
    h.renderer.setScene(nullptr);
    h.renderer.cleanup(h.context);
    h.context.waitIdle();
    const uint64_t vmaAfter = h.context.getVmaAllocatedBytes();
    REQUIRE(vmaAfter <= vmaBefore);
    REQUIRE(h.context.getValidationErrorCount() == 0u);
}

// ============================================================================
// Test 26 (Issue #3 + RC-NEW-1 + RC-NEW-2): Instantaneous Play->Pause Zero
//   MotionVectors Under Native 1.0x & TAAU 0.67x, Plus Bit-Exact Deterministic
//   GpuFrustumCuller Coplanar Albedo Stability
// ============================================================================

TEST_CASE("Test 26 (Issue #3 + RC-NEW-1/2): Instantaneous Play->Pause zero MotionVectors under Native & TAAU 0.67x, "
          "plus bit-exact GpuCull coplanar Native Albedo",
          "[lumen_gi][motion][culling][issue3][VulkanGPUTests]") {
    ScopedTempDir tmp("issue3_rcnew12_motion_cull");

    // --- Part A: Play->Pause MotionVectors hits exact 0.0 on Paused frame 1 under BOTH Native 1.0x & TAAU 0.67x ---
    const std::filesystem::path animFile = tmp.dir / "play_pause_motion.usda";
    {
        std::ofstream ofs(animFile);
        REQUIRE(ofs.good());
        ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
    startTimeCode = 1
    endTimeCode = 4
    timeCodesPerSecond = 24
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_Mover" {
            token outputs:surface.connect = </World/Looks/Mat_Mover/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.82, 0.35, 0.20)
                float inputs:roughness = 0.60
                token outputs:surface
            }
        }
    }
    def Mesh "MovingPanel" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Mover>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-0.7, -0.7, 0.0), (0.7, -0.7, 0.0), (0.7, 0.7, 0.0), (-0.7, 0.7, 0.0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
        double3 xformOp:translate.timeSamples = {
            1: (-0.5, 0.0, 0.0),
            2: ( 0.0, 0.0, 0.0),
            3: ( 0.5, 0.0, 0.0),
        }
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
}
)usda";
    }

    for (bool useTaau : {false, true}) {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);

        Scene scene;
        usd_vk::SceneLoadOptions opts{};
        opts.initialTimeCode = 1.0;
        REQUIRE(scene.load(animFile.string(), opts));

        h.renderer.setScene(&scene);
        h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 3.8f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        h.activeFovY = 45.0f;
        h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);
        h.renderer.setUpscalerConfig(
            useTaau ? usd_vk::UpscalerConfig{usd_vk::UpscalerBackend::BuiltinTAAU, 0.67f, 0.25f, true}
                    : usd_vk::UpscalerConfig{usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true});
        h.renderer.setDebugView(usd_vk::DebugView::MotionVectors);
        h.renderer.resetTemporalHistory();

        h.renderFrames(3, 0.0f);

        // Advance playback 1.0 -> 2.0 -> active non-zero motion vectors MUST appear!
        REQUIRE(scene.updateAnimationAtTimeCode(2.0));
        h.renderFrames(1, 0.04f);

        uint32_t w = 0u, hgt = 0u;
        std::vector<float> playMot;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, playMot));
        uint32_t activePlayPx = 0u;
        float maxPlayMot = 0.0f;
        for (size_t i = 0; i + 3u < playMot.size(); i += 4u) {
            const float m = std::max(std::abs(playMot[i + 0u]), std::abs(playMot[i + 1u]));
            maxPlayMot = std::max(maxPlayMot, m);
            if (m > 0.005f) {
                ++activePlayPx;
            }
        }
        REQUIRE(activePlayPx > 200u);
        REQUIRE(maxPlayMot > 0.02f);

        // Pause immediately (exact Application::setPlaying(false) path) -> Paused frame 1 MUST have ZERO motion ghosts!
        scene.clearTransformMotionHistory(/*suppressDynamicVertexMotion=*/true);
        h.renderFrames(1, 0.04f);

        std::vector<float> pauseMot;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, pauseMot));
        uint32_t activePausePx = 0u;
        float maxPauseMot = 0.0f;
        for (size_t i = 0; i + 3u < pauseMot.size(); i += 4u) {
            const float m = std::max(std::abs(pauseMot[i + 0u]), std::abs(pauseMot[i + 1u]));
            maxPauseMot = std::max(maxPauseMot, m);
            if (m > 0.001f) {
                ++activePausePx;
            }
        }
        SPDLOG_INFO("Test 26A (Play->Pause useTaau={}): play(activePx={}, max={:.4f}) -> pauseF1(activePx={}, "
                    "max={:.6f})",
                    useTaau, activePlayPx, maxPlayMot, activePausePx, maxPauseMot);
        CHECK(activePausePx == 0u);
        CHECK(maxPauseMot < 0.001f);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }

    // --- Part B: RC-NEW-1 Deterministic GPU Culling -> Bit-Exact 0-pixel Albedo stability on 32 coplanar quads ---
    {
        const std::filesystem::path coplanarFile = tmp.dir / "coplanar_gpu_cull.usda";
        {
            std::ofstream ofs(coplanarFile);
            REQUIRE(ofs.good());
            ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_Red" {
            token outputs:surface.connect = </World/Looks/Mat_Red/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.90, 0.12, 0.12)
                float inputs:roughness = 0.7
                token outputs:surface
            }
        }
        def Material "Mat_Cyan" {
            token outputs:surface.connect = </World/Looks/Mat_Cyan/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.10, 0.88, 0.90)
                float inputs:roughness = 0.7
                token outputs:surface
            }
        }
    }
)usda";
            // 32 strictly coplanar (z = 0.0) overlapping red/cyan meshes: any non-deterministic atomicAdd draw-order
            // scramble produces massive frame-to-frame red<->cyan z-fighting in Native 1.0x Albedo!
            for (int i = 0; i < 32; ++i) {
                const float x0 = -1.2f + 0.04f * static_cast<float>(i);
                const float y0 = -0.8f + 0.02f * static_cast<float>(i);
                ofs << "    def Mesh \"Coplanar_" << i << "\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
                    << "        rel material:binding = </World/Looks/" << ((i & 1) == 0 ? "Mat_Red" : "Mat_Cyan")
                    << ">\n"
                    << "        int[] faceVertexCounts = [4]\n"
                    << "        int[] faceVertexIndices = [0, 1, 2, 3]\n"
                    << "        point3f[] points = [(" << x0 << ", " << y0 << ", 0.0), (" << (x0 + 1.1f) << ", " << y0
                    << ", 0.0), (" << (x0 + 1.1f) << ", " << (y0 + 1.1f) << ", 0.0), (" << x0 << ", " << (y0 + 1.1f)
                    << ", 0.0)]\n"
                    << "        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "
                       "\"vertex\")\n"
                    << "    }\n";
            }
            ofs << "}\n";
        }

        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);

        Scene scene;
        REQUIRE(scene.load(coplanarFile.string()));
        h.renderer.setScene(&scene);
        h.renderer.setGpuCullingEnabled(true);
        h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true});
        h.renderer.setDebugView(usd_vk::DebugView::Albedo);
        h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 3.8f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        h.activeFovY = 45.0f;
        h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);
        h.renderer.resetTemporalHistory();
        h.renderFrames(4, 0.0f);

        uint32_t w = 0u, hgt = 0u;
        std::vector<uint8_t> refFrame;
        REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, refFrame));
        uint32_t nonBlackPx = 0u;
        for (size_t i = 0; i + 3u < refFrame.size(); i += 4u) {
            if (refFrame[i] > 20u || refFrame[i + 1u] > 20u || refFrame[i + 2u] > 20u) {
                ++nonBlackPx;
            }
        }
        REQUIRE(nonBlackPx > 5000u);

        uint32_t changedPx = 0u;
        for (int f = 0; f < 16; ++f) {
            h.renderer.render(h.context, 0.0f);
            h.context.waitIdle();
            std::vector<uint8_t> cur;
            REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, cur));
            REQUIRE(cur.size() == refFrame.size());
            for (size_t i = 0; i + 3u < cur.size(); i += 4u) {
                if (cur[i] != refFrame[i] || cur[i + 1u] != refFrame[i + 1u] || cur[i + 2u] != refFrame[i + 2u]) {
                    ++changedPx;
                }
            }
        }
        SPDLOG_INFO("Test 26B (RC-NEW-1 GpuCull coplanar Native Albedo 16f): nonBlackPx={}, changedPx={}", nonBlackPx,
                    changedPx);
        CHECK(changedPx == 0u);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}

// ============================================================================
// Test 27 (Issue #5A-2): GPU Mip-0 Knitwear OpaqueFabric Roughness Floor,
//   Authored Red Weave Albedo Preservation & Metalness Gloss Preservation
// ============================================================================

TEST_CASE("Test 27 (Issue #5A-2): GPU mip-0 OpaqueFabric knit-pore roughness floor eliminates mirror pinpricks while "
          "preserving authored weave contrast and metallic partner roughness",
          "[lumen_gi][material][fabric][issue5][VulkanGPUTests]") {
    ScopedTempDir tmp("issue5a2_gpu_fabric_floor");

    auto writeBc4 = [&](const std::filesystem::path& p, uint32_t w, uint32_t h,
                        const std::function<void(uint32_t bx, uint32_t by, uint8_t b[8])>& fillBlock) {
        const uint32_t bw = std::max(1u, (w + 3u) / 4u);
        const uint32_t bh = std::max(1u, (h + 3u) / 4u);
        const uint32_t linSize = bw * bh * 8u;
        uint8_t hdr[148]{};
        auto put32 = [&](size_t off, uint32_t v) { std::memcpy(hdr + off, &v, sizeof(uint32_t)); };
        put32(0, 0x20534444u);
        put32(4, 124u);
        put32(8, 0x00081007u);
        put32(12, h);
        put32(16, w);
        put32(20, linSize);
        put32(28, 1u);
        put32(76, 32u);
        put32(80, 0x4u);
        put32(84, 0x30315844u);
        put32(108, 0x1000u);
        put32(128, 80u); // DXGI_FORMAT_BC4_UNORM
        put32(132, 3u);
        put32(140, 1u);
        std::vector<uint8_t> data(linSize, 0u);
        for (uint32_t by = 0; by < bh; ++by) {
            for (uint32_t bx = 0; bx < bw; ++bx) {
                fillBlock(bx, by, data.data() + static_cast<size_t>((by * bw + bx) * 8u));
            }
        }
        std::ofstream ofs(p, std::ios::binary);
        REQUIRE(ofs.good());
        ofs.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
        ofs.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    };

    constexpr uint32_t kDim = 64u;
    const std::filesystem::path knitOpDds = tmp.dir / "knit_op.dds";
    const std::filesystem::path knitRgDds = tmp.dir / "knit_rg.dds";
    const std::filesystem::path knitMetDds = tmp.dir / "knit_met.dds";
    const std::filesystem::path knitColExr = tmp.dir / "knit_albedo.exr";

    // Single shared OpaqueFabric atlas (like ALab multi-UDIM tool_oxy_torch01):
    //  - Left 75% (u < 0.75, bx < 12): wool knit weave (25% pores opacity=0/roughness=0, 75% yarn opacity=1/roughness=0.72, metal=0)
    //  - Right 25% (u >= 0.75, bx >= 12): solid glossy metal trim (opacity=1, roughness=0.14, metal=1.0)
    writeBc4(knitOpDds, kDim, kDim, [](uint32_t bx, uint32_t, uint8_t b[8]) {
        if (bx >= 12u) {
            b[0] = 255u;
            b[1] = 255u;
            std::memset(b + 2, 0, 6);
            return;
        }
        b[0] = 255u;
        b[1] = 0u;
        uint64_t bits = 0u;
        for (int k = 12; k < 16; ++k) {
            bits |= (1ull << (3u * static_cast<uint32_t>(k)));
        }
        for (int i = 0; i < 6; ++i) {
            b[2 + i] = static_cast<uint8_t>((bits >> (8 * i)) & 0xFFu);
        }
    });
    writeBc4(knitRgDds, kDim, kDim, [](uint32_t bx, uint32_t, uint8_t b[8]) {
        if (bx >= 12u) {
            b[0] = 36u; // ~0.14 glossy metal trim
            b[1] = 32u;
            std::memset(b + 2, 0, 6);
            return;
        }
        b[0] = 184u; // ~0.72 wool yarn
        b[1] = 0u;   // 0.00 knit pore
        uint64_t bits = 0u;
        for (int k = 12; k < 16; ++k) {
            bits |= (1ull << (3u * static_cast<uint32_t>(k)));
        }
        for (int i = 0; i < 6; ++i) {
            b[2 + i] = static_cast<uint8_t>((bits >> (8 * i)) & 0xFFu);
        }
    });
    writeBc4(knitMetDds, kDim, kDim, [](uint32_t bx, uint32_t, uint8_t b[8]) {
        const uint8_t v = (bx >= 12u) ? 255u : 0u;
        b[0] = v;
        b[1] = v;
        std::memset(b + 2, 0, 6);
    });

    // Authored woven red albedo (alternating bright crimson yarn & dark shadow weave stripes)
    {
        const size_t nPx = static_cast<size_t>(kDim) * kDim;
        std::vector<float> pR(nPx), pG(nPx), pB(nPx);
        for (uint32_t y = 0; y < kDim; ++y) {
            for (uint32_t x = 0; x < kDim; ++x) {
                const bool brightYarn = ((x / 4u + y / 4u) & 1u) == 0u;
                const size_t i = static_cast<size_t>(y) * kDim + x;
                pR[i] = brightYarn ? 0.80f : 0.14f;
                pG[i] = brightYarn ? 0.08f : 0.02f;
                pB[i] = brightYarn ? 0.07f : 0.02f;
            }
        }
        EXRHeader header{};
        InitEXRHeader(&header);
        EXRImage image{};
        InitEXRImage(&image);
        image.num_channels = 3;
        image.width = static_cast<int>(kDim);
        image.height = static_cast<int>(kDim);
        float* ptrs[3] = {pB.data(), pG.data(), pR.data()};
        image.images = reinterpret_cast<unsigned char**>(ptrs);
        header.num_channels = 3;
        header.channels = static_cast<EXRChannelInfo*>(std::calloc(3, sizeof(EXRChannelInfo)));
        header.pixel_types = static_cast<int*>(std::calloc(3, sizeof(int)));
        header.requested_pixel_types = static_cast<int*>(std::calloc(3, sizeof(int)));
        const char* names[3] = {"B", "G", "R"};
        for (int c = 0; c < 3; ++c) {
            std::snprintf(header.channels[c].name, sizeof(header.channels[c].name), "%s", names[c]);
            header.pixel_types[c] = TINYEXR_PIXELTYPE_FLOAT;
            header.requested_pixel_types[c] = TINYEXR_PIXELTYPE_HALF;
        }
        const char* err = nullptr;
        const int ret = SaveEXRImageToFile(&image, &header, knitColExr.string().c_str(), &err);
        if (err) {
            FreeEXRErrorMessage(err);
        }
        std::free(header.channels);
        std::free(header.pixel_types);
        std::free(header.requested_pixel_types);
        REQUIRE(ret == TINYEXR_SUCCESS);
    }

    const std::filesystem::path sceneFile = tmp.dir / "knit_floor_gpu.usda";
    {
        std::ofstream ofs(sceneFile);
        REQUIRE(ofs.good());
        ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_RedKnitSweater" {
            token outputs:surface.connect = </World/Looks/Mat_RedKnitSweater/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor.connect = </World/Looks/Mat_RedKnitSweater/ColTex.outputs:rgb>
                float inputs:roughness.connect = </World/Looks/Mat_RedKnitSweater/RgTex.outputs:r>
                float inputs:opacity.connect = </World/Looks/Mat_RedKnitSweater/OpTex.outputs:r>
                float inputs:metallic.connect = </World/Looks/Mat_RedKnitSweater/MetTex.outputs:r>
                token outputs:surface
            }
            def Shader "ColTex" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./knit_albedo.exr@
                float2 inputs:st.connect = </World/Looks/Mat_RedKnitSweater/ST.outputs:result>
                float3 outputs:rgb
            }
            def Shader "RgTex" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./knit_rg.dds@
                float2 inputs:st.connect = </World/Looks/Mat_RedKnitSweater/ST.outputs:result>
                float outputs:r
            }
            def Shader "OpTex" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./knit_op.dds@
                float2 inputs:st.connect = </World/Looks/Mat_RedKnitSweater/ST.outputs:result>
                float outputs:r
            }
            def Shader "MetTex" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./knit_met.dds@
                float2 inputs:st.connect = </World/Looks/Mat_RedKnitSweater/ST.outputs:result>
                float outputs:r
            }
            def Shader "ST" {
                uniform token info:id = "UsdPrimvarReader_float2"
                token inputs:varname = "st"
                float2 outputs:result
            }
        }
    }
    def DistantLight "KeySun" {
        color3f inputs:color = (1.0, 0.98, 0.95)
        float inputs:intensity = 4.0
        bool inputs:normalize = true
        float3 xformOp:rotateXYZ = (-30, 20, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }
    def Mesh "SweaterQuad" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_RedKnitSweater>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1.35, -0.65, 0.0), (-0.05, -0.65, 0.0), (-0.05, 0.65, 0.0), (-1.35, 0.65, 0.0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
        texCoord2f[] primvars:st = [(0.05, 0.05), (0.70, 0.05), (0.70, 0.95), (0.05, 0.95)] (interpolation = "vertex")
    }
    def Mesh "MetalTrimQuad" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_RedKnitSweater>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(0.10, -0.65, 0.0), (1.35, -0.65, 0.0), (1.35, 0.65, 0.0), (0.10, 0.65, 0.0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
        texCoord2f[] primvars:st = [(0.78, 0.05), (0.96, 0.05), (0.96, 0.95), (0.78, 0.95)] (interpolation = "vertex")
    }
}
)usda";
    }

    HeadlessHarness h;
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);

    Scene scene;
    REQUIRE(scene.load(sceneFile.string()));
    const usd_vk::UsdMaterialData* knitMat = scene.findMaterialByPath("/World/Looks/Mat_RedKnitSweater");
    REQUIRE(knitMat != nullptr);
    REQUIRE(knitMat->opaqueFabricRoughnessFloor >= 0.50f);
    REQUIRE_FALSE(knitMat->isDielectricGlass);

    h.renderer.setScene(&scene);
    h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true});
    h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 2.2f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    h.activeFovY = 45.0f;
    h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);

    // 1. Inspect mip-0 RoughnessMetallic on SweaterQuad & MetalTrimQuad
    h.renderer.setDebugView(usd_vk::DebugView::RoughnessMetallic);
    h.renderer.resetTemporalHistory();
    h.renderFrames(4, 0.0f);

    uint32_t w = 0u, hgt = 0u;
    std::vector<float> rmHdr;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, rmHdr));
    const glm::mat4 vp = h.currentViewProj(w, hgt);

    const glm::vec4 swClip = vp * glm::vec4(-0.70f, 0.0f, 0.0f, 1.0f);
    const int swCx = static_cast<int>(std::lround(((swClip.x / swClip.w) * 0.5f + 0.5f) * static_cast<float>(w)));
    const int swCy = static_cast<int>(std::lround(((swClip.y / swClip.w) * 0.5f + 0.5f) * static_cast<float>(hgt)));
    float swMinRough = 1.0f;
    uint32_t swPinpricks = 0u;
    uint32_t swCount = 0u;
    for (int y = std::max(0, swCy - 24); y <= std::min(static_cast<int>(hgt) - 1, swCy + 24); ++y) {
        for (int x = std::max(0, swCx - 24); x <= std::min(static_cast<int>(w) - 1, swCx + 24); ++x) {
            const float rough = rmHdr[(static_cast<size_t>(y) * w + static_cast<size_t>(x)) * 4u + 0u];
            swMinRough = std::min(swMinRough, rough);
            if (rough < 0.45f) {
                ++swPinpricks;
            }
            ++swCount;
        }
    }
    REQUIRE(swCount > 1500u);
    CHECK(swPinpricks == 0u);
    CHECK(swMinRough >= 0.45f);

    const ImageStats metalRm = sampleWorldROI(rmHdr, w, hgt, vp, glm::vec3(0.72f, 0.0f, 0.0f), 16);
    REQUIRE(metalRm.sampleCount > 200u);
    CHECK(metalRm.mean.r < 0.25f); // Glossy metal roughness preserved despite shared opacity texture!
    CHECK(metalRm.mean.g > 0.85f); // Metalness channel preserved!

    // 2. Verify authored red knit weave albedo contrast is intact (NOT overwritten!)
    h.renderer.setDebugView(usd_vk::DebugView::Albedo);
    h.renderFrames(3, 0.0f);
    std::vector<float> albHdr;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, albHdr));
    float minRed = 1e9f, maxRed = 0.0f;
    for (int y = std::max(0, swCy - 24); y <= std::min(static_cast<int>(hgt) - 1, swCy + 24); ++y) {
        for (int x = std::max(0, swCx - 24); x <= std::min(static_cast<int>(w) - 1, swCx + 24); ++x) {
            const float r = albHdr[(static_cast<size_t>(y) * w + static_cast<size_t>(x)) * 4u + 0u];
            minRed = std::min(minRed, r);
            maxRed = std::max(maxRed, r);
        }
    }
    SPDLOG_INFO("Test 27 (Issue #5A-2): knitFloor={:.3f} swMinRough={:.3f} pinpricks={} metalRough={:.3f} "
                "weaveRed=[{:.3f}..{:.3f}]",
                knitMat->opaqueFabricRoughnessFloor, swMinRough, swPinpricks, metalRm.mean.r, minRed, maxRed);
    CHECK((maxRed - minRed) > 0.30f);
    REQUIRE(h.context.getValidationErrorCount() == 0u);
}

// ============================================================================
// Test 28 (Issue #33 Comprehensive): 48 Occluded Lights + Curved Thin Metal +
//   Clear Refractive Glass + SurfaceCache Stability + --no-rt Fallback
// ============================================================================

TEST_CASE("Test 28 (Issue #33): 48-light occluded room with curved thin metal, clear refractive glass, SurfaceCache "
          "in-process stability & --no-rt fallback",
          "[lumen_gi][stability][glass][surface_cache][issue33][VulkanGPUTests]") {
    ScopedTempDir tmp("issue33_48lights_metal_glass");
    const std::filesystem::path sceneFile = tmp.dir / "stress_48lights.usda";
    {
        std::ofstream ofs(sceneFile);
        REQUIRE(ofs.good());
        ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_Wall" {
            token outputs:surface.connect = </World/Looks/Mat_Wall/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.58, 0.56, 0.52)
                float inputs:roughness = 0.78
                token outputs:surface
            }
        }
        def Material "Mat_ThinCopper" {
            token outputs:surface.connect = </World/Looks/Mat_ThinCopper/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.92, 0.58, 0.38)
                float inputs:metallic = 0.98
                float inputs:roughness = 0.16
                token outputs:surface
            }
        }
        def Material "Mat_ClearGlass" {
            token outputs:surface.connect = </World/Looks/Mat_ClearGlass/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.96, 0.99, 1.0)
                float inputs:roughness = 0.02
                float inputs:metallic = 0.0
                float inputs:ior = 1.5
                float inputs:opacity = 0.05
                float inputs:opacityThreshold = 0.0
                token outputs:surface
            }
        }
    }

    def Mesh "BackWall" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Wall>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-5.0, -2.0, -1.6), (5.0, -2.0, -1.6), (5.0, 3.5, -1.6), (-5.0, 3.5, -1.6)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
    def Mesh "Floor" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Wall>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-5.0, -1.2, -2.0), (5.0, -1.2, -2.0), (5.0, -1.2, 4.0), (-5.0, -1.2, 4.0)]
        normal3f[] normals = [(0, 1, 0), (0, 1, 0), (0, 1, 0), (0, 1, 0)] (interpolation = "vertex")
    }
    def Mesh "LightBaffle" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Wall>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-4.0, 1.4, -1.2), (4.0, 1.4, -1.2), (4.0, 1.4, 0.2), (-4.0, 1.4, 0.2)]
        normal3f[] normals = [(0, -1, 0), (0, -1, 0), (0, -1, 0), (0, -1, 0)] (interpolation = "vertex")
    }
    def Mesh "ClearGlassPane" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_ClearGlass>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(0.35, -0.75, 0.15), (1.55, -0.75, 0.15), (1.55, 0.75, 0.15), (0.35, 0.75, 0.15)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
)usda";
        // High-curvature thin copper cylinder at x = -0.95 (radius 0.09 m, 16 segments)
        constexpr int kSegs = 16;
        constexpr float kRad = 0.09f;
        constexpr float kCx = -0.95f;
        ofs << "    def Mesh \"ThinCopperCylinder\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
            << "        rel material:binding = </World/Looks/Mat_ThinCopper>\n"
            << "        int[] faceVertexCounts = [";
        for (int s = 0; s < kSegs; ++s) {
            ofs << (s > 0 ? ", " : "") << "4";
        }
        ofs << "]\n        int[] faceVertexIndices = [";
        for (int s = 0; s < kSegs; ++s) {
            const int sNext = (s + 1) % kSegs;
            ofs << (s > 0 ? ", " : "") << (s * 2) << ", " << (sNext * 2) << ", " << (sNext * 2 + 1) << ", "
                << (s * 2 + 1);
        }
        ofs << "]\n        point3f[] points = [";
        for (int s = 0; s < kSegs; ++s) {
            const float a = static_cast<float>(s) * (6.28318530718f / static_cast<float>(kSegs));
            const float px = kCx + kRad * std::cos(a);
            const float pz = kRad * std::sin(a);
            ofs << (s > 0 ? ", " : "") << "(" << px << ", -0.75, " << pz << "), (" << px << ", 0.75, " << pz << ")";
        }
        ofs << "]\n        normal3f[] normals = [";
        for (int s = 0; s < kSegs; ++s) {
            const float a = static_cast<float>(s) * (6.28318530718f / static_cast<float>(kSegs));
            const float nx = std::cos(a);
            const float nz = std::sin(a);
            ofs << (s > 0 ? ", " : "") << "(" << nx << ", 0, " << nz << "), (" << nx << ", 0, " << nz << ")";
        }
        ofs << "] (interpolation = \"vertex\")\n    }\n";

        // 48 local lights: 24 visible in front of baffle + 24 occluded behind/above baffle (stresses skewed RIS!)
        for (int i = 0; i < 48; ++i) {
            const float x = -3.5f + 7.0f * (static_cast<float>(i % 12) / 11.0f);
            const int row = i / 12;
            const float y = (row < 2) ? 2.2f : 1.0f;
            const float z = (row == 0) ? -0.8f : ((row == 1) ? -0.3f : ((row == 2) ? 1.5f : 2.6f));
            const float intensity = (i % 6 == 0) ? 36.0f : 8.5f;
            ofs << "    def SphereLight \"Lamp_" << i << "\" {\n"
                << "        float inputs:intensity = " << intensity << "\n"
                << "        float inputs:radius = 0.14\n"
                << "        color3f inputs:color = (" << (0.80f + 0.04f * static_cast<float>(i % 5)) << ", "
                << (0.84f + 0.03f * static_cast<float>((i + 2) % 5)) << ", "
                << (0.96f - 0.04f * static_cast<float>(i % 4)) << ")\n"
                << "        double3 xformOp:translate = (" << x << ", " << y << ", " << z << ")\n"
                << "        uniform token[] xformOpOrder = [\"xformOp:translate\"]\n"
                << "    }\n";
        }
        ofs << "}\n";
    }

    // --- Part A: Hardware RT active (Native 1.0x Final + SurfaceCache) ---
    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);

        Scene scene;
        REQUIRE(scene.load(sceneFile.string()));
        REQUIRE(scene.getLightCount() == 48u);
        h.renderer.setScene(&scene);
        h.camera.setFromPose(glm::vec3(0.0f, 0.1f, 3.6f), glm::vec3(0.0f, 0.0f, -0.5f), glm::vec3(0.0f, 1.0f, 0.0f));
        h.activeFovY = 45.0f;
        h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);
        h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true});
        h.renderer.setDebugView(usd_vk::DebugView::Final);
        h.renderer.resetTemporalHistory();
        h.renderFrames(32, 0.0f);

        uint32_t w = 0u, hgt = 0u;
        std::vector<float> hdrFinal;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrFinal));
        const glm::mat4 vp = h.currentViewProj(w, hgt);

        const ImageStats wallHdr = sampleWorldROI(hdrFinal, w, hgt, vp, glm::vec3(-0.15f, 0.0f, -1.6f), 12);
        const ImageStats cylHdr = sampleWorldROI(hdrFinal, w, hgt, vp, glm::vec3(-0.95f, 0.0f, 0.09f), 6);
        const ImageStats glassHdr = sampleWorldROI(hdrFinal, w, hgt, vp, glm::vec3(0.95f, 0.0f, 0.15f), 12);
        REQUIRE(wallHdr.meanLuminance > 0.10f);
        REQUIRE(cylHdr.meanLuminance > 0.08f);
        REQUIRE(glassHdr.meanLuminance > 0.08f);

        std::vector<std::vector<uint8_t>> seqFinal;
        seqFinal.reserve(16u);
        for (int f = 0; f < 16; ++f) {
            h.renderer.render(h.context, 0.0f);
            h.context.waitIdle();
            std::vector<uint8_t> rgba;
            REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, rgba));
            seqFinal.push_back(std::move(rgba));
        }

        const MultiFrameRangeStats wallRng =
            computeRgba8RangeROI(seqFinal, w, hgt, vp, glm::vec3(-0.15f, 0.0f, -1.6f), 12);
        const MultiFrameRangeStats cylRng =
            computeRgba8RangeROI(seqFinal, w, hgt, vp, glm::vec3(-0.95f, 0.0f, 0.09f), 6);
        const MultiFrameRangeStats glassRng =
            computeRgba8RangeROI(seqFinal, w, hgt, vp, glm::vec3(0.95f, 0.0f, 0.15f), 12);

        CHECK(wallRng.meanRange < 1.5f);
        CHECK(wallRng.p95Range < 3.5f);
        CHECK(cylRng.meanRange < 2.0f);
        CHECK(cylRng.p95Range < 5.0f);
        CHECK(glassRng.meanRange < 2.0f);
        CHECK(glassRng.p95Range < 5.0f);

        // SurfaceCache in-process stability (must NOT disco-checkerboard on 48 occluded lights!)
        h.renderer.setDebugView(usd_vk::DebugView::SurfaceCache);
        h.renderFrames(4, 0.0f);
        std::vector<float> scHdr;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, scHdr));
        const ImageStats scWallHdr = sampleWorldROI(scHdr, w, hgt, vp, glm::vec3(-0.15f, 0.0f, -1.6f), 16);
        REQUIRE(scWallHdr.meanLuminance > 0.08f);

        std::vector<std::vector<uint8_t>> seqSc;
        seqSc.reserve(16u);
        for (int f = 0; f < 16; ++f) {
            h.renderer.render(h.context, 0.0f);
            h.context.waitIdle();
            std::vector<uint8_t> rgba;
            REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, rgba));
            seqSc.push_back(std::move(rgba));
        }
        const MultiFrameRangeStats scRng = computeRgba8RangeROI(seqSc, w, hgt, vp, glm::vec3(-0.15f, 0.0f, -1.6f), 16);
        SPDLOG_INFO("Test 28A (48-light RT): wall(mean={:.2f},p95={:.2f}) cyl(mean={:.2f},p95={:.2f}) "
                    "glass(mean={:.2f},p95={:.2f}) SC(mean={:.2f},p95={:.2f},lum={:.3f})",
                    wallRng.meanRange, wallRng.p95Range, cylRng.meanRange, cylRng.p95Range, glassRng.meanRange,
                    glassRng.p95Range, scRng.meanRange, scRng.p95Range, scWallHdr.meanLuminance);
        CHECK(scRng.meanRange < 1.5f);
        CHECK(scRng.p95Range < 4.0f);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }

    // --- Part B: --no-rt Screen-Space Fallback Stability on 48-light room ---
    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/true, 320u, 180u);

        Scene scene;
        REQUIRE(scene.load(sceneFile.string()));
        h.renderer.setScene(&scene);
        h.camera.setFromPose(glm::vec3(0.0f, 0.1f, 3.6f), glm::vec3(0.0f, 0.0f, -0.5f), glm::vec3(0.0f, 1.0f, 0.0f));
        h.activeFovY = 45.0f;
        h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);
        h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true});
        h.renderer.setDebugView(usd_vk::DebugView::Final);
        h.renderer.resetTemporalHistory();
        h.renderFrames(32, 0.0f);

        uint32_t w = 0u, hgt = 0u;
        std::vector<float> hdrNoRt;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdrNoRt));
        const glm::mat4 vp = h.currentViewProj(w, hgt);
        const ImageStats wallHdr = sampleWorldROI(hdrNoRt, w, hgt, vp, glm::vec3(-0.15f, 0.0f, -1.6f), 12);
        REQUIRE(wallHdr.meanLuminance > 0.10f);

        std::vector<std::vector<uint8_t>> seqNoRt;
        seqNoRt.reserve(16u);
        for (int f = 0; f < 16; ++f) {
            h.renderer.render(h.context, 0.0f);
            h.context.waitIdle();
            std::vector<uint8_t> rgba;
            REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, rgba));
            seqNoRt.push_back(std::move(rgba));
        }
        const MultiFrameRangeStats wallRng =
            computeRgba8RangeROI(seqNoRt, w, hgt, vp, glm::vec3(-0.15f, 0.0f, -1.6f), 12);
        const MultiFrameRangeStats cylRng =
            computeRgba8RangeROI(seqNoRt, w, hgt, vp, glm::vec3(-0.95f, 0.0f, 0.09f), 6);
        SPDLOG_INFO("Test 28B (48-light --no-rt): wall(mean={:.2f},p95={:.2f}) cyl(mean={:.2f},p95={:.2f})",
                    wallRng.meanRange, wallRng.p95Range, cylRng.meanRange, cylRng.p95Range);
        CHECK(wallRng.meanRange < 1.5f);
        CHECK(wallRng.p95Range < 3.5f);
        CHECK(cylRng.meanRange < 2.0f);
        CHECK(cylRng.p95Range < 5.0f);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}

// ============================================================================
// Test 29 (Issues #34 & #35 at TAAU 0.50x & 0.67x): Sub-Pixel Curves +
//   Non-Curve Micro-Wire Grid Stability in Albedo & Final, Dark-After-Bright
//   Static-Curve Zero-Ghosting Check, and Selection AA Band Zero-Crawl
// ============================================================================

TEST_CASE("Test 29 (Issues #34 & #35 at 0.50x/0.67x): Sub-pixel curves & non-curve micro-wires stability, "
          "dark-after-bright static-curve zero-ghosting & selection AA band range",
          "[lumen_gi][taau][curves][selection][issue34][issue35][VulkanGPUTests]") {
    ScopedTempDir tmp("issue34_35_taau050");
    const std::filesystem::path sceneFile = tmp.dir / "taau050_curves_wires_sel.usda";
    {
        std::ofstream ofs(sceneFile);
        REQUIRE(ofs.good());
        ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
    startTimeCode = 1
    endTimeCode = 2
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_Fur" {
            token outputs:surface.connect = </World/Looks/Mat_Fur/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.92, 0.88, 0.82)
                float inputs:roughness = 0.65
                token outputs:surface
            }
        }
        def Material "Mat_Wire" {
            token outputs:surface.connect = </World/Looks/Mat_Wire/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.90, 0.72, 0.32)
                float inputs:metallic = 0.85
                float inputs:roughness = 0.25
                token outputs:surface
            }
        }
        def Material "Mat_Back" {
            token outputs:surface.connect = </World/Looks/Mat_Back/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.08, 0.10, 0.12)
                float inputs:roughness = 0.85
                token outputs:surface
            }
        }
        def Material "Mat_SelectBox" {
            token outputs:surface.connect = </World/Looks/Mat_SelectBox/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.35, 0.38, 0.42)
                float inputs:roughness = 0.65
                token outputs:surface
            }
        }
    }

    def DistantLight "SwitchableSun" {
        color3f inputs:color = (1.0, 0.98, 0.94)
        float inputs:intensity.timeSamples = {
            1: 4.5,
            2: 0.0,
        }
        bool inputs:normalize = true
        float3 xformOp:rotateXYZ = (-20, 15, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }

    def Mesh "DarkBack" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Back>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-3.0, -1.8, -0.05), (3.0, -1.8, -0.05), (3.0, 1.8, -0.05), (-3.0, 1.8, -0.05)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }

    def Mesh "SelectTarget" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_SelectBox>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-0.30, -0.45, 0.05), (0.30, -0.45, 0.05), (0.30, 0.45, 0.05), (-0.30, 0.45, 0.05)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }

    def BasisCurves "SubPixelFur" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Fur>
        uniform token type = "linear"
)usda";
        constexpr int kStrands = 48;
        ofs << "        int[] curveVertexCounts = [";
        for (int i = 0; i < kStrands; ++i) {
            ofs << (i > 0 ? ", " : "") << "2";
        }
        ofs << "]\n        float[] widths = [";
        for (int i = 0; i < kStrands * 2; ++i) {
            ofs << (i > 0 ? ", " : "") << "0.006";
        }
        ofs << "] (interpolation = \"vertex\")\n        point3f[] points = [";
        for (int i = 0; i < kStrands; ++i) {
            const float x = -1.55f + static_cast<float>(i) * (0.95f / static_cast<float>(kStrands - 1));
            ofs << (i > 0 ? ", " : "") << "(" << x << ", -0.55, 0.0), (" << (x + 0.04f) << ", 0.55, 0.0)";
        }
        ofs << "]\n    }\n";

        // Non-curve micro-mesh wire grid on right side (CURVE_MATID_BIT == 0! 20 thin 0.009m-wide quads)
        constexpr int kWires = 20;
        ofs << "    def Mesh \"NonCurveMicroWireGrid\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
            << "        rel material:binding = </World/Looks/Mat_Wire>\n"
            << "        int[] faceVertexCounts = [";
        for (int i = 0; i < kWires; ++i) {
            ofs << (i > 0 ? ", " : "") << "4";
        }
        ofs << "]\n        int[] faceVertexIndices = [";
        for (int i = 0; i < kWires; ++i) {
            ofs << (i > 0 ? ", " : "") << (i * 4) << ", " << (i * 4 + 1) << ", " << (i * 4 + 2) << ", " << (i * 4 + 3);
        }
        ofs << "]\n        point3f[] points = [";
        for (int i = 0; i < kWires; ++i) {
            const float x = 0.60f + static_cast<float>(i) * (0.95f / static_cast<float>(kWires - 1));
            ofs << (i > 0 ? ", " : "") << "(" << x << ", -0.55, 0.0), (" << (x + 0.009f) << ", -0.55, 0.0), ("
                << (x + 0.049f) << ", 0.55, 0.0), (" << (x + 0.040f) << ", 0.55, 0.0)";
        }
        ofs << "]\n        normal3f[] normals = [";
        for (int i = 0; i < kWires * 4; ++i) {
            ofs << (i > 0 ? ", " : "") << "(0, 0, 1)";
        }
        ofs << "] (interpolation = \"vertex\")\n    }\n}\n";
    }

    HeadlessHarness h;
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 480u, 270u);

    Scene scene;
    usd_vk::SceneLoadOptions opts{};
    opts.initialTimeCode = 1.0;
    opts.curveMode = usd_vk::CurveTessellationMode::Ribbon;
    REQUIRE(scene.load(sceneFile.string(), opts));

    h.renderer.setScene(&scene);
    h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 3.2f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    h.activeFovY = 45.0f;
    h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);

    uint32_t w = 0u, hgt = 0u;
    const glm::mat4 vp = h.currentViewProj(480u, 270u);

    // 1. Issue #34 at TAAU 0.50x in BOTH Albedo (0 lighting!) AND Final on BOTH curves AND non-curve micro-wires
    h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::BuiltinTAAU, 0.50f, 0.25f, true});
    for (usd_vk::DebugView view : {usd_vk::DebugView::Albedo, usd_vk::DebugView::Final}) {
        h.renderer.setDebugView(view);
        h.renderer.resetTemporalHistory();
        h.renderFrames(32, 0.0f);

        std::vector<float> hdr;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdr));
        const ImageStats furHdr = sampleWorldROI(hdr, w, hgt, vp, glm::vec3(-1.05f, 0.0f, 0.0f), 16);
        const ImageStats wireHdr = sampleWorldROI(hdr, w, hgt, vp, glm::vec3(1.08f, 0.0f, 0.0f), 16);
        REQUIRE(furHdr.meanLuminance > 0.10f);
        REQUIRE(wireHdr.meanLuminance > 0.08f);

        std::vector<std::vector<uint8_t>> seq;
        seq.reserve(16u);
        for (int f = 0; f < 16; ++f) {
            h.renderer.render(h.context, 0.0f);
            h.context.waitIdle();
            std::vector<uint8_t> rgba;
            REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, rgba));
            seq.push_back(std::move(rgba));
        }
        const MultiFrameRangeStats furRng = computeRgba8RangeROI(seq, w, hgt, vp, glm::vec3(-1.05f, 0.0f, 0.0f), 16);
        const MultiFrameRangeStats wireRng = computeRgba8RangeROI(seq, w, hgt, vp, glm::vec3(1.08f, 0.0f, 0.0f), 16);
        SPDLOG_INFO("Test 29A (Issue #34 TAAU 0.50x view={}): fur(mean={:.2f},p95={:.2f},lum={:.3f}) "
                    "wire(mean={:.2f},p95={:.2f},lum={:.3f})",
                    static_cast<int>(view), furRng.meanRange, furRng.p95Range, furHdr.meanLuminance, wireRng.meanRange,
                    wireRng.p95Range, wireHdr.meanLuminance);
        CHECK(furRng.meanRange < 1.5f);
        CHECK(furRng.p95Range < 3.5f);
        CHECK(wireRng.meanRange < 1.5f);
        CHECK(wireRng.p95Range < 3.5f);
    }

    // 2. Dark-after-bright static-curve zero-ghosting check (light OFF, ZERO resetTemporalHistory!)
    std::vector<float> furLitHdr;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, furLitHdr));
    const ImageStats furLit = sampleWorldROI(furLitHdr, w, hgt, vp, glm::vec3(-1.05f, 0.0f, 0.0f), 16);
    REQUIRE(furLit.meanLuminance > 0.15f);

    REQUIRE(scene.updateAnimationAtTimeCode(2.0)); // SwitchableSun intensity -> 0.0, camera & fur stay 100% static!
    h.renderFrames(18, 0.04f);

    std::vector<float> furDarkHdr;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, furDarkHdr));
    const ImageStats furDark = sampleWorldROI(furDarkHdr, w, hgt, vp, glm::vec3(-1.05f, 0.0f, 0.0f), 16);
    SPDLOG_INFO("Test 29B (Dark-after-bright static fur TAAU 0.50x): litLum={:.3f} -> after18f(no-reset)={:.3f}",
                furLit.meanLuminance, furDark.meanLuminance);
    CHECK(furDark.meanLuminance < furLit.meanLuminance * 0.35f);

    // 3. Issue #35 at BOTH 0.67x & 0.50x: 0 core flips AND low 2-px dilated AA band sRGB range!
    REQUIRE(scene.updateAnimationAtTimeCode(1.0));
    usd_vk::SelectionSet sel;
    sel.setSingle("/World/SelectTarget");
    h.renderer.setSelection(sel);
    h.renderer.setDebugView(usd_vk::DebugView::Albedo);

    for (float scale : {0.67f, 0.50f}) {
        h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::BuiltinTAAU, scale, 0.25f, true});
        h.renderer.resetTemporalHistory();
        h.renderFrames(32, 0.0f);

        std::vector<std::vector<uint8_t>> compSeq;
        compSeq.reserve(16u);
        for (int f = 0; f < 16; ++f) {
            h.renderer.render(h.context, 0.0f);
            h.context.waitIdle();
            std::vector<uint8_t> comp;
            REQUIRE(h.renderer.captureCompositeRGBA8(h.context, w, hgt, comp));
            compSeq.push_back(std::move(comp));
        }

        const size_t pxCount = static_cast<size_t>(w) * hgt;
        std::vector<uint8_t> everCore(pxCount, 0u);
        std::vector<uint8_t> alwaysCore(pxCount, 1u);
        for (const auto& fr : compSeq) {
            for (size_t p = 0; p < pxCount; ++p) {
                if (isPrimaryOrangePx(fr, p * 4u)) {
                    everCore[p] = 1u;
                } else {
                    alwaysCore[p] = 0u;
                }
            }
        }
        uint32_t everCount = 0u, flipCount = 0u;
        for (size_t p = 0; p < pxCount; ++p) {
            if (everCore[p]) {
                ++everCount;
                if (!alwaysCore[p]) {
                    ++flipCount;
                }
            }
        }
        REQUIRE(everCount > 150u);

        // 2-px dilated AA band around every core outline pixel
        std::vector<uint8_t> bandMask(pxCount, 0u);
        for (uint32_t y = 0; y < hgt; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                if (!everCore[static_cast<size_t>(y) * w + x]) {
                    continue;
                }
                for (int dy = -2; dy <= 2; ++dy) {
                    for (int dx = -2; dx <= 2; ++dx) {
                        const int nx = std::clamp(static_cast<int>(x) + dx, 0, static_cast<int>(w) - 1);
                        const int ny = std::clamp(static_cast<int>(y) + dy, 0, static_cast<int>(hgt) - 1);
                        bandMask[static_cast<size_t>(ny) * w + static_cast<size_t>(nx)] = 1u;
                    }
                }
            }
        }

        std::vector<float> bandRanges;
        int maxBandCh = 0;
        double bandSum = 0.0;
        for (size_t p = 0; p < pxCount; ++p) {
            if (!bandMask[p]) {
                continue;
            }
            int mnR = 255, mxR = 0, mnG = 255, mxG = 0, mnB = 255, mxB = 0;
            for (const auto& fr : compSeq) {
                mnR = std::min(mnR, static_cast<int>(fr[p * 4u + 0u]));
                mxR = std::max(mxR, static_cast<int>(fr[p * 4u + 0u]));
                mnG = std::min(mnG, static_cast<int>(fr[p * 4u + 1u]));
                mxG = std::max(mxG, static_cast<int>(fr[p * 4u + 1u]));
                mnB = std::min(mnB, static_cast<int>(fr[p * 4u + 2u]));
                mxB = std::max(mxB, static_cast<int>(fr[p * 4u + 2u]));
            }
            maxBandCh = std::max(maxBandCh, std::max(mxR - mnR, std::max(mxG - mnG, mxB - mnB)));
            const float avgD = static_cast<float>((mxR - mnR) + (mxG - mnG) + (mxB - mnB)) / 3.0f;
            bandRanges.push_back(avgD);
            bandSum += avgD;
        }
        REQUIRE(!bandRanges.empty());
        std::sort(bandRanges.begin(), bandRanges.end());
        const double bandMean = bandSum / static_cast<double>(bandRanges.size());
        const float bandP95 = bandRanges[static_cast<size_t>(bandRanges.size() * 0.95)];

        const float flipFrac = static_cast<float>(flipCount) / static_cast<float>(everCount);
        SPDLOG_INFO(
            "Test 29C (Issue #35 TAAU {:.2f}x Albedo): ever={}, flips={} ({:.2f}%), bandPx={}, bandMean={:.3f}, "
            "bandP95={:.2f}, maxCh={}",
            scale, everCount, flipCount, flipFrac * 100.0f, bandRanges.size(), bandMean, bandP95, maxBandCh);
        CHECK(flipFrac < 0.01f);
        CHECK(bandMean < 0.5);
        CHECK(bandP95 < 1.5f);
        CHECK(maxBandCh <= 3);
    }
    REQUIRE(h.context.getValidationErrorCount() == 0u);
}

// ============================================================================
// Test 30 (RC-NEW-3): Volumetric Cloud Plume Static Temporal Stability
// ============================================================================

TEST_CASE("Test 30 (RC-NEW-3): Volumetric cloud plume static 16-frame zero-boil stability (Scene 06)",
          "[lumen_gi][scene06][volumetrics][stability][VulkanGPUTests]") {
    HeadlessHarness h;
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 480u, 270u);

    Scene scene;
    REQUIRE(scene.load(scenePath("06_curves_points_volumes.usda").string()));
    REQUIRE(scene.getVolumeCount() >= 1u);

    h.renderer.setScene(&scene);
    h.renderer.setVolumetricsEnabled(true);
    h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true});
    h.renderer.setDebugView(usd_vk::DebugView::Final);
    h.applySceneCamera(scene, 0);
    h.renderFrames(32, 0.0f);

    uint32_t w = 0u, hgt = 0u;
    std::vector<float> hdr;
    REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdr));
    const glm::mat4 vp = h.currentViewProj(w, hgt);
    const ImageStats cloudHdr = sampleWorldROI(hdr, w, hgt, vp, glm::vec3(1.25f, 1.15f, -0.15f), 20);
    REQUIRE(cloudHdr.nonFiniteCount == 0u);
    REQUIRE(cloudHdr.meanLuminance > 0.02f);

    std::vector<std::vector<uint8_t>> seq;
    seq.reserve(16u);
    for (int f = 0; f < 16; ++f) {
        h.renderer.render(h.context, 0.0f);
        h.context.waitIdle();
        std::vector<uint8_t> rgba;
        REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, rgba));
        seq.push_back(std::move(rgba));
    }

    const MultiFrameRangeStats cloudRng = computeRgba8RangeROI(seq, w, hgt, vp, glm::vec3(1.25f, 1.15f, -0.15f), 20);
    SPDLOG_INFO("Test 30 (RC-NEW-3 Scene06 Volumetric Cloud 16f): lum={:.4f}, mean={:.3f}, p95={:.2f}, max={:.2f}",
                cloudHdr.meanLuminance, cloudRng.meanRange, cloudRng.p95Range, cloudRng.maxRange);
    REQUIRE(cloudRng.sampleCount > 100u);
    CHECK(cloudRng.meanRange < 1.0f);
    CHECK(cloudRng.p95Range < 2.5f);
    REQUIRE(h.context.getValidationErrorCount() == 0u);
}

// ============================================================================
// Test 31 (Dynamic Lighting Anti-Freeze): 30% Dim, Slow Continuous Fade &
//   Isoluminant Green->Magenta Swap on Flat AND High-Contrast Textured Walls
//   Under Native 1.0x & TAAU 0.50x (Zero resetTemporalHistory!)
// ============================================================================

TEST_CASE("Test 31 (Dynamic Anti-Freeze): 30% dim, slow continuous fade & isoluminant Green->Magenta on flat & "
          "textured walls under Native 1.0x & TAAU 0.50x with zero history reset",
          "[lumen_gi][stability][dynamic][taau][VulkanGPUTests]") {
    ScopedTempDir tmp("dynamic_anti_freeze");

    // High-contrast checkerboard EXR texture (boxSpan > 0.35 so naive distOutBox TAAU gates freeze!)
    const std::filesystem::path checkerExr = tmp.dir / "checker.exr";
    {
        constexpr size_t kDim = 64u;
        std::vector<float> pR(kDim * kDim), pG(kDim * kDim), pB(kDim * kDim);
        for (size_t y = 0u; y < kDim; ++y) {
            for (size_t x = 0u; x < kDim; ++x) {
                const bool hi = (((x / 4u) + (y / 4u)) & 1u) == 0u;
                const float v = hi ? 0.78f : 0.22f;
                pR[y * kDim + x] = v;
                pG[y * kDim + x] = v;
                pB[y * kDim + x] = v;
            }
        }
        EXRHeader header{};
        InitEXRHeader(&header);
        EXRImage image{};
        InitEXRImage(&image);
        image.num_channels = 3;
        image.width = static_cast<int>(kDim);
        image.height = static_cast<int>(kDim);
        float* ptrs[3] = {pB.data(), pG.data(), pR.data()};
        image.images = reinterpret_cast<unsigned char**>(ptrs);
        header.num_channels = 3;
        header.channels = static_cast<EXRChannelInfo*>(std::calloc(3, sizeof(EXRChannelInfo)));
        header.pixel_types = static_cast<int*>(std::calloc(3, sizeof(int)));
        header.requested_pixel_types = static_cast<int*>(std::calloc(3, sizeof(int)));
        const char* names[3] = {"B", "G", "R"};
        for (int c = 0; c < 3; ++c) {
            std::snprintf(header.channels[c].name, sizeof(header.channels[c].name), "%s", names[c]);
            header.pixel_types[c] = TINYEXR_PIXELTYPE_FLOAT;
            header.requested_pixel_types[c] = TINYEXR_PIXELTYPE_HALF;
        }
        const char* err = nullptr;
        const int ret = SaveEXRImageToFile(&image, &header, checkerExr.string().c_str(), &err);
        if (err) {
            FreeEXRErrorMessage(err);
        }
        std::free(header.channels);
        std::free(header.pixel_types);
        std::free(header.requested_pixel_types);
        REQUIRE(ret == TINYEXR_SUCCESS);
    }

    const std::filesystem::path sceneFile = tmp.dir / "dynamic_anti_freeze.usda";
    {
        std::ofstream ofs(sceneFile);
        REQUIRE(ofs.good());
        ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
    startTimeCode = 1
    endTimeCode = 65
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_Flat" {
            token outputs:surface.connect = </World/Looks/Mat_Flat/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.70, 0.70, 0.70)
                float inputs:roughness = 0.80
                token outputs:surface
            }
        }
        def Material "Mat_Textured" {
            token outputs:surface.connect = </World/Looks/Mat_Textured/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor.connect = </World/Looks/Mat_Textured/Tex.outputs:rgb>
                float inputs:roughness = 0.80
                token outputs:surface
            }
            def Shader "Tex" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @./checker.exr@
                float2 inputs:st.connect = </World/Looks/Mat_Textured/ST.outputs:result>
                float3 outputs:rgb
            }
            def Shader "ST" {
                uniform token info:id = "UsdPrimvarReader_float2"
                token inputs:varname = "st"
                float2 outputs:result
            }
        }
    }
    def DistantLight "MainLight" {
        color3f inputs:color.timeSamples = {
            1: (1.0, 1.0, 1.0),
            2: (1.0, 1.0, 1.0),
            10: (1.0, 1.0, 1.0),
            55: (1.0, 1.0, 1.0),
            60: (0.05, 0.80, 0.05),
            61: (0.95, 0.42, 0.95),
        }
        float inputs:intensity.timeSamples = {
            1: 4.0,
            2: 2.8,
            10: 4.0,
            55: 0.6,
            60: 3.5,
            61: 3.5,
        }
        bool inputs:normalize = true
        float3 xformOp:rotateXYZ = (-20, 10, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }
    def Mesh "FlatWall" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Flat>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-2.2, -1.2, 0), (-0.1, -1.2, 0), (-0.1, 1.2, 0), (-2.2, 1.2, 0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
    def Mesh "TexturedWall" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Textured>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(0.1, -1.2, 0), (2.2, -1.2, 0), (2.2, 1.2, 0), (0.1, 1.2, 0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
        texCoord2f[] primvars:st = [(0,0), (3,0), (3,3), (0,3)] (interpolation = "vertex")
    }
}
)usda";
    }

    HeadlessHarness h;
    INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);

    Scene scene;
    usd_vk::SceneLoadOptions opts{};
    opts.initialTimeCode = 1.0;
    REQUIRE(scene.load(sceneFile.string(), opts));

    h.renderer.setScene(&scene);
    h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 3.8f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    h.activeFovY = 45.0f;
    h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);
    h.renderer.setDebugView(usd_vk::DebugView::Final);

    uint32_t w = 0u, hgt = 0u;
    const glm::mat4 vp = h.currentViewProj(320u, 180u);

    for (bool useTaau050 : {false, true}) {
        h.renderer.setUpscalerConfig(
            useTaau050 ? usd_vk::UpscalerConfig{usd_vk::UpscalerBackend::BuiltinTAAU, 0.50f, 0.25f, true}
                       : usd_vk::UpscalerConfig{usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true});

        // --- A: 30% Step Dim (4.0 -> 2.8) after 40 converged static frames, ZERO history reset! ---
        REQUIRE(scene.updateAnimationAtTimeCode(2.0));
        h.renderer.resetTemporalHistory();
        h.renderFrames(16, 0.0f);
        std::vector<float> gtDim;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, gtDim));
        const ImageStats flatGtDim = sampleWorldROI(gtDim, w, hgt, vp, glm::vec3(-1.15f, 0.0f, 0.0f), 14);
        const ImageStats texGtDim = sampleWorldROI(gtDim, w, hgt, vp, glm::vec3(1.15f, 0.0f, 0.0f), 14);

        REQUIRE(scene.updateAnimationAtTimeCode(1.0));
        h.renderer.resetTemporalHistory();
        h.renderFrames(40, 0.0f);
        std::vector<float> preDim;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, preDim));
        const ImageStats flatPre = sampleWorldROI(preDim, w, hgt, vp, glm::vec3(-1.15f, 0.0f, 0.0f), 14);
        const ImageStats texPre = sampleWorldROI(preDim, w, hgt, vp, glm::vec3(1.15f, 0.0f, 0.0f), 14);
        REQUIRE(flatPre.mean.g > flatGtDim.mean.g + 0.15f);
        REQUIRE(texPre.mean.g > texGtDim.mean.g + 0.10f);

        REQUIRE(scene.updateAnimationAtTimeCode(2.0));
        h.renderFrames(16, 0.0f);
        std::vector<float> postDim;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, postDim));
        const ImageStats flatPost = sampleWorldROI(postDim, w, hgt, vp, glm::vec3(-1.15f, 0.0f, 0.0f), 14);
        const ImageStats texPost = sampleWorldROI(postDim, w, hgt, vp, glm::vec3(1.15f, 0.0f, 0.0f), 14);
        const float flatDimRec =
            (flatPre.mean.g - flatPost.mean.g) / std::max(flatPre.mean.g - flatGtDim.mean.g, 1e-5f);
        const float texDimRec = (texPre.mean.g - texPost.mean.g) / std::max(texPre.mean.g - texGtDim.mean.g, 1e-5f);

        // --- B: Slow Continuous Dimmer Fade (4.0 -> 0.6 over 45 frames) after 40 converged frames ---
        REQUIRE(scene.updateAnimationAtTimeCode(55.0));
        h.renderer.resetTemporalHistory();
        h.renderFrames(16, 0.0f);
        std::vector<float> gtFade;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, gtFade));
        const ImageStats flatGtFade = sampleWorldROI(gtFade, w, hgt, vp, glm::vec3(-1.15f, 0.0f, 0.0f), 14);
        const ImageStats texGtFade = sampleWorldROI(gtFade, w, hgt, vp, glm::vec3(1.15f, 0.0f, 0.0f), 14);

        REQUIRE(scene.updateAnimationAtTimeCode(10.0));
        h.renderer.resetTemporalHistory();
        h.renderFrames(40, 0.0f);
        for (int tc = 11; tc <= 55; ++tc) {
            REQUIRE(scene.updateAnimationAtTimeCode(static_cast<double>(tc)));
            h.renderer.render(h.context, 0.04f);
            h.context.waitIdle();
        }
        std::vector<float> postFade;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, postFade));
        const ImageStats flatFade = sampleWorldROI(postFade, w, hgt, vp, glm::vec3(-1.15f, 0.0f, 0.0f), 14);
        const ImageStats texFade = sampleWorldROI(postFade, w, hgt, vp, glm::vec3(1.15f, 0.0f, 0.0f), 14);

        // --- C: Isoluminant Color Swap (Green -> Magenta) after 40 converged frames, ZERO reset! ---
        REQUIRE(scene.updateAnimationAtTimeCode(61.0));
        h.renderer.resetTemporalHistory();
        h.renderFrames(16, 0.0f);
        std::vector<float> gtMag;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, gtMag));
        const ImageStats flatGtMag = sampleWorldROI(gtMag, w, hgt, vp, glm::vec3(-1.15f, 0.0f, 0.0f), 14);
        const ImageStats texGtMag = sampleWorldROI(gtMag, w, hgt, vp, glm::vec3(1.15f, 0.0f, 0.0f), 14);

        REQUIRE(scene.updateAnimationAtTimeCode(60.0));
        h.renderer.resetTemporalHistory();
        h.renderFrames(40, 0.0f);
        std::vector<float> preGrn;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, preGrn));
        const ImageStats flatGrn = sampleWorldROI(preGrn, w, hgt, vp, glm::vec3(-1.15f, 0.0f, 0.0f), 14);
        const ImageStats texGrn = sampleWorldROI(preGrn, w, hgt, vp, glm::vec3(1.15f, 0.0f, 0.0f), 14);
        REQUIRE(flatGtMag.mean.r > flatGrn.mean.r + 0.35f);

        REQUIRE(scene.updateAnimationAtTimeCode(61.0));
        h.renderFrames(16, 0.0f);
        std::vector<float> postMag;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, postMag));
        const ImageStats flatMag = sampleWorldROI(postMag, w, hgt, vp, glm::vec3(-1.15f, 0.0f, 0.0f), 14);
        const ImageStats texMag = sampleWorldROI(postMag, w, hgt, vp, glm::vec3(1.15f, 0.0f, 0.0f), 14);
        const float flatHueRec = (flatMag.mean.r - flatGrn.mean.r) / std::max(flatGtMag.mean.r - flatGrn.mean.r, 1e-5f);
        const float texHueRec = (texMag.mean.r - texGrn.mean.r) / std::max(texGtMag.mean.r - texGrn.mean.r, 1e-5f);

        SPDLOG_INFO("Test 31 (taau050={}): 30%%Dim rec=(flat {:.1f}%%, tex {:.1f}%%) | SlowFade err=(flat {:+.3f}, tex "
                    "{:+.3f}) | IsoGrn->Mag rec=(flat {:.1f}%%, tex {:.1f}%%)",
                    useTaau050, flatDimRec * 100.0f, texDimRec * 100.0f, flatFade.mean.g - flatGtFade.mean.g,
                    texFade.mean.g - texGtFade.mean.g, flatHueRec * 100.0f, texHueRec * 100.0f);

        CHECK(flatDimRec > 0.80f);
        CHECK(texDimRec > 0.70f);
        CHECK(std::abs(flatFade.mean.g - flatGtFade.mean.g) < 0.08f);
        CHECK(std::abs(texFade.mean.g - texGtFade.mean.g) < 0.08f);
        CHECK(flatHueRec > 0.85f);
        CHECK(texHueRec > 0.75f);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}

// ============================================================================
// Test 32 (RC-33.2b + #35 Geocache Occluder): SurfaceCache Cross-Run
//   Determinism Across Cold Runs & Selection Mask Unlock Behind Static Bar
// ============================================================================

TEST_CASE("Test 32 (RC-33.2b & #35): Deterministic SurfaceCache across cold runs & deforming selection unlock behind "
          "static foreground occluder",
          "[lumen_gi][surface_cache][selection][determinism][VulkanGPUTests]") {
    ScopedTempDir tmp("sc_determinism_and_sel_occluder");

    // --- Part A: SurfaceCache Cross-Run Determinism (two independent cold Renderer runs on multi-material room) ---
    const std::filesystem::path scFile = tmp.dir / "sc_determinism.usda";
    {
        std::ofstream ofs(scFile);
        REQUIRE(ofs.good());
        ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_Red" {
            token outputs:surface.connect = </World/Looks/Mat_Red/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.78, 0.16, 0.14)
                float inputs:roughness = 0.80
                token outputs:surface
            }
        }
        def Material "Mat_Teal" {
            token outputs:surface.connect = </World/Looks/Mat_Teal/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.14, 0.68, 0.72)
                float inputs:roughness = 0.75
                token outputs:surface
            }
        }
        def Material "Mat_White" {
            token outputs:surface.connect = </World/Looks/Mat_White/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.76, 0.74, 0.70)
                float inputs:roughness = 0.85
                token outputs:surface
            }
        }
    }
    def Mesh "BackWall" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_White>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-3, -1.5, -1.2), (3, -1.5, -1.2), (3, 2.5, -1.2), (-3, 2.5, -1.2)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
)usda";
        // Adjacent 3cm-wide alternating red/teal strips sharing 5cm SurfaceCache voxels -> stresses Pass 3a race!
        for (int i = 0; i < 36; ++i) {
            const float x0 = -1.8f + 0.10f * static_cast<float>(i);
            const float x1 = x0 + 0.048f;
            ofs << "    def Mesh \"Strip_" << i << "\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
                << "        rel material:binding = </World/Looks/" << ((i & 1) == 0 ? "Mat_Red" : "Mat_Teal") << ">\n"
                << "        int[] faceVertexCounts = [4]\n"
                << "        int[] faceVertexIndices = [0, 1, 2, 3]\n"
                << "        point3f[] points = [(" << x0 << ", -0.9, -1.18), (" << x1 << ", -0.9, -1.18), (" << x1
                << ", 0.9, -1.18), (" << x0 << ", 0.9, -1.18)]\n"
                << "        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "
                   "\"vertex\")\n"
                << "    }\n";
        }
        for (int i = 0; i < 12; ++i) {
            const float x = -2.2f + 0.40f * static_cast<float>(i);
            ofs << "    def SphereLight \"Lamp_" << i << "\" {\n"
                << "        float inputs:intensity = 10.0\n"
                << "        float inputs:radius = 0.12\n"
                << "        color3f inputs:color = (1.0, 0.94, 0.86)\n"
                << "        double3 xformOp:translate = (" << x << ", 1.5, 0.8)\n"
                << "        uniform token[] xformOpOrder = [\"xformOp:translate\"]\n"
                << "    }\n";
        }
        ofs << "}\n";
    }

    auto runColdSurfaceCache = [&](HeadlessHarness& h, std::vector<uint8_t>& outRgba, uint32_t& outW, uint32_t& outH) {
        Scene scene;
        REQUIRE(scene.load(scFile.string()));
        h.renderer.setScene(&scene);
        h.camera.setFromPose(glm::vec3(0.0f, 0.1f, 3.2f), glm::vec3(0.0f, 0.0f, -1.2f), glm::vec3(0.0f, 1.0f, 0.0f));
        h.activeFovY = 45.0f;
        h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);
        h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true});
        h.renderer.setDebugView(usd_vk::DebugView::SurfaceCache);
        h.renderer.resetTemporalHistory();
        h.renderFrames(24, 0.0f);
        REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, outW, outH, outRgba));
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    };

    std::vector<uint8_t> scRun1, scRun2;
    uint32_t scW = 0u, scH = 0u;
    {
        HeadlessHarness h1;
        INIT_HARNESS_OR_SKIP(h1, /*forceDisableRT=*/false, 320u, 180u);
        runColdSurfaceCache(h1, scRun1, scW, scH);
    }
    {
        HeadlessHarness h2;
        INIT_HARNESS_OR_SKIP(h2, /*forceDisableRT=*/false, 320u, 180u);
        runColdSurfaceCache(h2, scRun2, scW, scH);
    }
    REQUIRE(scRun1.size() == scRun2.size());
    uint32_t litPx = 0u;
    uint32_t diffGt2 = 0u;
    int maxDiff = 0;
    for (size_t i = 0; i + 3u < scRun1.size(); i += 4u) {
        if (scRun1[i] > 15u || scRun1[i + 1u] > 15u || scRun1[i + 2u] > 15u) {
            ++litPx;
        }
        const int d = (std::abs(static_cast<int>(scRun1[i]) - static_cast<int>(scRun2[i])) +
                       std::abs(static_cast<int>(scRun1[i + 1u]) - static_cast<int>(scRun2[i + 1u])) +
                       std::abs(static_cast<int>(scRun1[i + 2u]) - static_cast<int>(scRun2[i + 2u]))) /
                      3;
        if (d > 2) {
            ++diffGt2;
        }
        maxDiff = std::max(maxDiff, d);
    }
    SPDLOG_INFO("Test 32A (RC-33.2b SurfaceCache Cold Run1 vs Run2): litPx={}, diff>2={}, maxDiff={}", litPx, diffGt2,
                maxDiff);
    REQUIRE(litPx > 5000u);
    CHECK(diffGt2 == 0u);
    CHECK(maxDiff <= 2);

    // --- Part B: Deforming Geocache Selected Mesh Moving Behind Static Foreground Bar (zero stuck TAAU outline!) ---
    const std::filesystem::path selGeoFile = tmp.dir / "sel_geocache_occluder.usda";
    {
        std::ofstream ofs(selGeoFile);
        REQUIRE(ofs.good());
        ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
    startTimeCode = 1
    endTimeCode = 2
)
def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_Bar" {
            token outputs:surface.connect = </World/Looks/Mat_Bar/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.28, 0.30, 0.34)
                float inputs:roughness = 0.7
                token outputs:surface
            }
        }
        def Material "Mat_Sel" {
            token outputs:surface.connect = </World/Looks/Mat_Sel/PBR.outputs:surface>
            def Shader "PBR" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.50, 0.48, 0.44)
                float inputs:roughness = 0.7
                token outputs:surface
            }
        }
    }
    def Mesh "StaticFrontBar" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Bar>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-0.22, -1.0, 0.45), (0.22, -1.0, 0.45), (0.22, 1.0, 0.45), (-0.22, 1.0, 0.45)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
    def Mesh "DeformingSelectedQuad" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_Sel>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points.timeSamples = {
            1: [(-0.55, -0.45, 0.0), (0.55, -0.45, 0.0), (0.55, 0.45, 0.0), (-0.55, 0.45, 0.0)],
            2: [( 1.85, -0.45, 0.0), (2.55, -0.45, 0.0), (2.55, 0.45, 0.0), ( 1.85, 0.45, 0.0)],
        }
        normal3f[] normals (interpolation = "vertex")
        normal3f[] normals.timeSamples = {
            1: [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)],
            2: [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)],
        }
    }
}
)usda";
    }

    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);

        Scene scene;
        usd_vk::SceneLoadOptions opts{};
        opts.initialTimeCode = 1.0;
        REQUIRE(scene.load(selGeoFile.string(), opts));
        REQUIRE(!scene.getDynamicPrototypeIds().empty());

        h.renderer.setScene(&scene);
        h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 3.8f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        h.activeFovY = 45.0f;
        h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);
        h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::BuiltinTAAU, 0.50f, 0.25f, true});
        h.renderer.setDebugView(usd_vk::DebugView::Albedo);

        usd_vk::SelectionSet sel;
        sel.setSingle("/World/DeformingSelectedQuad");
        h.renderer.setSelection(sel);
        h.renderer.resetTemporalHistory();
        h.renderFrames(24, 0.0f); // Locks SelectionMaskTAAU prevCount == 16 along StaticFrontBar border!

        uint32_t w = 0u, hgt = 0u;
        std::vector<uint8_t> compBefore;
        REQUIRE(h.renderer.captureCompositeRGBA8(h.context, w, hgt, compBefore));
        uint32_t orangeCenterBefore = 0u;
        for (uint32_t y = 0; y < hgt; ++y) {
            for (uint32_t x = w / 4u; x < (w * 3u) / 4u; ++x) {
                if (isPrimaryOrangePx(compBefore, (static_cast<size_t>(y) * w + x) * 4u)) {
                    ++orangeCenterBefore;
                }
            }
        }
        REQUIRE(orangeCenterBefore > 100u);

        // Deform selected mesh completely away via in-place dynamic geocache refit (NO selection change!)
        REQUIRE(scene.updateAnimationAtTimeCode(2.0));
        h.renderFrames(16, 0.04f);

        std::vector<uint8_t> compAfter;
        REQUIRE(h.renderer.captureCompositeRGBA8(h.context, w, hgt, compAfter));
        uint32_t orangeCenterAfter = 0u;
        uint32_t orangeRightAfter = 0u;
        for (uint32_t y = 0; y < hgt; ++y) {
            for (uint32_t x = w / 4u; x < (w * 3u) / 4u; ++x) {
                if (isPrimaryOrangePx(compAfter, (static_cast<size_t>(y) * w + x) * 4u)) {
                    ++orangeCenterAfter;
                }
            }
            for (uint32_t x = (w * 3u) / 4u; x < w; ++x) {
                if (isPrimaryOrangePx(compAfter, (static_cast<size_t>(y) * w + x) * 4u)) {
                    ++orangeRightAfter;
                }
            }
        }
        SPDLOG_INFO("Test 32B (#35 Deforming Selection Behind Static Bar 0.50x): centerOrange {} -> {}, rightOrange={}",
                    orangeCenterBefore, orangeCenterAfter, orangeRightAfter);
        CHECK(orangeCenterAfter == 0u);
        CHECK(orangeRightAfter > 100u);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}

TEST_CASE("Test 33 (Issue #2A): Steady-state animated GPU stability across RT, --no-rt, --async-compute, "
          "--gpu-skinning & Wireframe with real animated pixel verification",
          "[lumen_gi][issue2][stability][VulkanGPUTests]") {
    auto countDifferingPixels = [](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b,
                                   int threshold = 15) -> uint32_t {
        if (a.size() != b.size() || (a.size() % 4u) != 0u) {
            return 0u;
        }
        uint32_t diffCount = 0u;
        for (size_t i = 0; i < a.size(); i += 4u) {
            const int dr = std::abs(static_cast<int>(a[i + 0u]) - static_cast<int>(b[i + 0u]));
            const int dg = std::abs(static_cast<int>(a[i + 1u]) - static_cast<int>(b[i + 1u]));
            const int db = std::abs(static_cast<int>(a[i + 2u]) - static_cast<int>(b[i + 2u]));
            if (std::max({dr, dg, db}) >= threshold) {
                ++diffCount;
            }
        }
        return diffCount;
    };

    const std::string spinningCube = scenePath("spinning_cube.usda").string();
    const std::string walkCycle = scenePath("walk_cycle.usda").string();

    // --- Part A: Hardware RT steady-state animated rigid transform stability + pixel motion proof ---
    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);

        Scene scene;
        REQUIRE(scene.load(spinningCube));
        h.renderer.setScene(&scene);
        h.applySceneCamera(scene, 0);

        // Cold load + settle both ping-pong frame slots before measuring steady-state deltas
        h.renderFrames(2, 0.0f);
        REQUIRE(scene.updateAnimationAtTimeCode(2.0));
        REQUIRE(h.renderer.render(h.context, 0.08f));
        REQUIRE(scene.updateAnimationAtTimeCode(4.0));
        REQUIRE(h.renderer.render(h.context, 0.16f));

        uint32_t w = 0u, hgt = 0u;
        std::vector<uint8_t> frameEarly;
        REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, frameEarly));
        REQUIRE(w == 320u);
        REQUIRE(hgt == 180u);

        const uint64_t waitIdle0 = h.context.getWaitIdleCount();
        const uint64_t singleTime0 = h.context.getSingleTimeSubmitCount();
        const uint32_t vmaAllocs0 = h.context.getVmaAllocationCount();
        const auto stats0 = h.renderer.getGIStats();

        for (int step = 0; step < 10; ++step) {
            const double tc = 8.0 + static_cast<double>(step) * 3.0;
            REQUIRE(scene.updateAnimationAtTimeCode(tc));
            REQUIRE(h.renderer.render(h.context, static_cast<float>(tc / 24.0)));
        }

        const uint64_t waitIdleDelta = h.context.getWaitIdleCount() - waitIdle0;
        const uint64_t singleTimeDelta = h.context.getSingleTimeSubmitCount() - singleTime0;
        const uint32_t vmaAllocsAfter = h.context.getVmaAllocationCount();
        const auto stats1 = h.renderer.getGIStats();

        REQUIRE(waitIdleDelta == 0u);
        REQUIRE(singleTimeDelta == 0u);
        REQUIRE(vmaAllocsAfter == vmaAllocs0);
        REQUIRE(stats1.tlasAllocationCount == stats0.tlasAllocationCount);
        REQUIRE(stats1.lightUploadCount == stats0.lightUploadCount);
        REQUIRE(stats1.instanceMappingRevision == stats0.instanceMappingRevision);
        if (stats1.rtActive) {
            REQUIRE(stats1.tlasInPlaceRebuildCount >= stats0.tlasInPlaceRebuildCount + 10u);
        } else {
            REQUIRE(stats1.tlasInPlaceRebuildCount == stats0.tlasInPlaceRebuildCount);
        }

        std::vector<uint8_t> frameLate;
        REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, frameLate));
        REQUIRE(countDifferingPixels(frameEarly, frameLate) > 50u);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }

    // --- Part B: --no-rt fallback steady-state animated stability + pixel motion proof ---
    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/true, 320u, 180u);

        Scene scene;
        REQUIRE(scene.load(spinningCube));
        h.renderer.setScene(&scene);
        h.applySceneCamera(scene, 0);

        h.renderFrames(2, 0.0f);
        REQUIRE(scene.updateAnimationAtTimeCode(2.0));
        REQUIRE(h.renderer.render(h.context, 0.08f));
        REQUIRE(scene.updateAnimationAtTimeCode(4.0));
        REQUIRE(h.renderer.render(h.context, 0.16f));

        uint32_t w = 0u, hgt = 0u;
        std::vector<uint8_t> frameEarly;
        REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, frameEarly));

        const uint64_t waitIdle0 = h.context.getWaitIdleCount();
        const uint64_t singleTime0 = h.context.getSingleTimeSubmitCount();
        const uint32_t vmaAllocs0 = h.context.getVmaAllocationCount();
        const auto stats0 = h.renderer.getGIStats();
        REQUIRE_FALSE(stats0.rtActive);

        for (int step = 0; step < 8; ++step) {
            const double tc = 8.0 + static_cast<double>(step) * 4.0;
            REQUIRE(scene.updateAnimationAtTimeCode(tc));
            REQUIRE(h.renderer.render(h.context, static_cast<float>(tc / 24.0)));
        }

        const auto stats1 = h.renderer.getGIStats();
        REQUIRE(h.context.getWaitIdleCount() == waitIdle0);
        REQUIRE(h.context.getSingleTimeSubmitCount() == singleTime0);
        REQUIRE(h.context.getVmaAllocationCount() == vmaAllocs0);
        REQUIRE(stats1.lightUploadCount == stats0.lightUploadCount);
        REQUIRE(stats1.instanceMappingRevision == stats0.instanceMappingRevision);

        std::vector<uint8_t> frameLate;
        REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, frameLate));
        REQUIRE(countDifferingPixels(frameEarly, frameLate) > 50u);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }

    // --- Part C: --async-compute steady-state animated stability + Wireframe mode transition ---
    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);
        h.renderer.setAsyncComputeEnabled(true);

        Scene scene;
        REQUIRE(scene.load(spinningCube));
        h.renderer.setScene(&scene);
        h.applySceneCamera(scene, 0);

        h.renderFrames(2, 0.0f);
        REQUIRE(scene.updateAnimationAtTimeCode(2.0));
        REQUIRE(h.renderer.render(h.context, 0.08f));
        REQUIRE(scene.updateAnimationAtTimeCode(4.0));
        REQUIRE(h.renderer.render(h.context, 0.16f));

        const uint64_t waitIdle0 = h.context.getWaitIdleCount();
        const uint64_t singleTime0 = h.context.getSingleTimeSubmitCount();
        const uint32_t vmaAllocs0 = h.context.getVmaAllocationCount();
        const auto stats0 = h.renderer.getGIStats();

        for (int step = 0; step < 8; ++step) {
            const double tc = 8.0 + static_cast<double>(step) * 3.0;
            REQUIRE(scene.updateAnimationAtTimeCode(tc));
            REQUIRE(h.renderer.render(h.context, static_cast<float>(tc / 24.0)));
        }

        const auto stats1 = h.renderer.getGIStats();
        REQUIRE(h.context.getWaitIdleCount() == waitIdle0);
        REQUIRE(h.context.getSingleTimeSubmitCount() == singleTime0);
        REQUIRE(h.context.getVmaAllocationCount() == vmaAllocs0);
        REQUIRE(stats1.tlasAllocationCount == stats0.tlasAllocationCount);
        if (stats1.rtActive) {
            REQUIRE(stats1.tlasInPlaceRebuildCount >= stats0.tlasInPlaceRebuildCount + 8u);
        } else {
            REQUIRE(stats1.tlasInPlaceRebuildCount == stats0.tlasInPlaceRebuildCount);
        }

        // Transition AsyncCompute -> Wireframe (with animated frames) -> AsyncCompute cleanly
        h.renderer.setWireframeMode(true);
        for (int step = 0; step < 3; ++step) {
            const double tc = 36.0 + static_cast<double>(step) * 2.0;
            REQUIRE(scene.updateAnimationAtTimeCode(tc));
            REQUIRE(h.renderer.render(h.context, static_cast<float>(tc / 24.0)));
        }
        h.renderer.setWireframeMode(false);
        for (int step = 0; step < 3; ++step) {
            const double tc = 44.0 + static_cast<double>(step) * 2.0;
            REQUIRE(scene.updateAnimationAtTimeCode(tc));
            REQUIRE(h.renderer.render(h.context, static_cast<float>(tc / 24.0)));
        }
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }

    // --- Part D: --gpu-skinning steady-state animated stability + real deformed pose pixel proof ---
    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);
        h.renderer.setGpuSkinningEnabled(true);

        Scene scene;
        scene.setGpuSkinningEnabled(true);
        REQUIRE(scene.load(walkCycle));
        h.renderer.setScene(&scene);
        h.applySceneCamera(scene, 0);

        h.renderFrames(2, 0.0f);
        REQUIRE(scene.updateAnimationAtTimeCode(2.0));
        REQUIRE(h.renderer.render(h.context, 0.08f));
        REQUIRE(scene.updateAnimationAtTimeCode(4.0));
        REQUIRE(h.renderer.render(h.context, 0.16f));

        uint32_t w = 0u, hgt = 0u;
        std::vector<uint8_t> poseEarly;
        REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, poseEarly));

        const uint64_t waitIdle0 = h.context.getWaitIdleCount();
        const uint64_t singleTime0 = h.context.getSingleTimeSubmitCount();
        const uint32_t vmaAllocs0 = h.context.getVmaAllocationCount();
        const auto stats0 = h.renderer.getGIStats();

        for (int step = 0; step < 10; ++step) {
            const double tc = 6.0 + static_cast<double>(step) * 1.5;
            REQUIRE(scene.updateAnimationAtTimeCode(tc));
            REQUIRE(h.renderer.render(h.context, static_cast<float>(tc / 24.0)));
        }

        const auto stats1 = h.renderer.getGIStats();
        REQUIRE(h.context.getWaitIdleCount() == waitIdle0);
        REQUIRE(h.context.getSingleTimeSubmitCount() == singleTime0);
        REQUIRE(h.context.getVmaAllocationCount() == vmaAllocs0);
        REQUIRE(stats1.tlasAllocationCount == stats0.tlasAllocationCount);
        REQUIRE(stats1.lightUploadCount == stats0.lightUploadCount);
        REQUIRE(stats1.instanceMappingRevision == stats0.instanceMappingRevision);
        if (stats1.rtActive) {
            REQUIRE(stats1.tlasInPlaceRebuildCount >= stats0.tlasInPlaceRebuildCount + 10u);
            REQUIRE(stats1.blasRefitCount >= stats0.blasRefitCount + 10u);
        } else {
            REQUIRE(stats1.blasRefitCount == stats0.blasRefitCount);
        }

        std::vector<uint8_t> poseLate;
        REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, w, hgt, poseLate));
        REQUIRE(countDifferingPixels(poseEarly, poseLate) > 50u);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}

TEST_CASE("Test 34 (Issue #2B): Staggered periodic BLAS rebuilds, async picking during animation, "
          "#3 resting motion + simultaneous light change & markDeviceLost() clean shutdown",
          "[lumen_gi][issue2][stability][VulkanGPUTests]") {
    const std::string spinningCube = scenePath("spinning_cube.usda").string();
    const std::string walkCycle = scenePath("walk_cycle.usda").string();

    // --- Part A: Staggered periodic clean dynamic BLAS rebuilds (MODE_BUILD_KHR w/ ALLOW_UPDATE) ---
    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);
        h.renderer.setGpuSkinningEnabled(true);

        Scene scene;
        scene.setGpuSkinningEnabled(true);
        REQUIRE(scene.load(walkCycle));
        h.renderer.setScene(&scene);
        h.applySceneCamera(scene, 0);

        h.renderFrames(2, 0.0f);
        h.renderer.setPeriodicBlasRebuildInterval(4u);

        const uint64_t waitIdle0 = h.context.getWaitIdleCount();
        const uint64_t singleTime0 = h.context.getSingleTimeSubmitCount();
        const uint32_t vmaAllocs0 = h.context.getVmaAllocationCount();
        const auto stats0 = h.renderer.getGIStats();

        for (int step = 1; step <= 12; ++step) {
            const double tc = static_cast<double>(step) * 1.5;
            REQUIRE(scene.updateAnimationAtTimeCode(tc));
            REQUIRE(h.renderer.render(h.context, static_cast<float>(tc / 24.0)));
        }

        const auto stats1 = h.renderer.getGIStats();
        REQUIRE(h.context.getWaitIdleCount() == waitIdle0);
        REQUIRE(h.context.getSingleTimeSubmitCount() == singleTime0);
        REQUIRE(h.context.getVmaAllocationCount() == vmaAllocs0);
        REQUIRE(stats1.tlasAllocationCount == stats0.tlasAllocationCount);
        if (stats1.rtActive) {
            REQUIRE(stats1.blasRefitCount > stats0.blasRefitCount);
            REQUIRE(stats1.blasPeriodicRebuildCount >= stats0.blasPeriodicRebuildCount + 2u);
        } else {
            REQUIRE(stats1.blasPeriodicRebuildCount == stats0.blasPeriodicRebuildCount);
        }
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }

    // --- Part B: Async GPU picking stays valid (zero dropped picks) during active animation ---
    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);

        Scene scene;
        REQUIRE(scene.load(spinningCube));
        h.renderer.setScene(&scene);
        h.applySceneCamera(scene, 0);

        h.renderFrames(2, 0.0f);

        bool gotPick = false;
        usd_vk::GpuPickResult receivedPick{};
        h.renderer.setPickResultCallback([&](const usd_vk::GpuPickResult& res) {
            if (res.userTag == 777u) {
                gotPick = true;
                receivedPick = res;
            }
        });

        const uint64_t waitIdle0 = h.context.getWaitIdleCount();
        const uint64_t singleTime0 = h.context.getSingleTimeSubmitCount();
        const uint64_t mappingRev0 = h.renderer.getGIStats().instanceMappingRevision;

        for (int step = 1; step <= 8; ++step) {
            const double tc = static_cast<double>(step) * 3.0;
            REQUIRE(scene.updateAnimationAtTimeCode(tc));
            if (step == 2) {
                usd_vk::GpuPickRequest req{};
                req.normU = 0.5f;
                req.normV = 0.5f;
                req.op = usd_vk::SelectionOp::Replace;
                req.userTag = 777u;
                h.renderer.requestPointPick(req);
            }
            REQUIRE(h.renderer.render(h.context, static_cast<float>(tc / 24.0)));
        }

        REQUIRE(h.context.getWaitIdleCount() == waitIdle0);
        REQUIRE(h.context.getSingleTimeSubmitCount() == singleTime0);
        REQUIRE(h.renderer.getGIStats().instanceMappingRevision == mappingRev0);
        REQUIRE(gotPick);
        REQUIRE(receivedPick.hit);
        REQUIRE(receivedPick.sceneInstanceIndex < scene.getInstanceCount());
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }

    // --- Part C: #3 resting motion flush + simultaneous animated light change on the SAME frame ---
    {
        ScopedTempDir tmp("issue2_rest_motion_plus_light");
        const std::filesystem::path sceneFile = tmp.dir / "rest_and_light.usda";
        {
            std::ofstream ofs(sceneFile);
            REQUIRE(ofs.good());
            ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    startTimeCode = 1
    endTimeCode = 3
    timeCodesPerSecond = 24
    metersPerUnit = 1.0
    upAxis = "Y"
)

def Xform "World" {
    def Scope "Looks" {
        def Material "Mat_White" {
            token outputs:surface.connect = </World/Looks/Mat_White/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.75, 0.75, 0.75)
                float inputs:roughness = 0.7
                token outputs:surface
            }
        }
    }

    def DistantLight "Sun" {
        color3f inputs:color = (1.0, 1.0, 1.0)
        float inputs:intensity.timeSamples = {
            1: 1.0,
            2: 1.0,
            3: 10.0,
        }
        bool inputs:normalize = true
        float3 xformOp:rotateXYZ = (-35, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }

    def Mesh "MovingWall" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/Mat_White>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1.5, -1.5, 0.0), (1.5, -1.5, 0.0), (1.5, 1.5, 0.0), (-1.5, 1.5, 0.0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
        double3 xformOp:translate.timeSamples = {
            1: (-0.2, 0.0, 0.0),
            2: (0.1, 0.0, 0.0),
            3: (0.1, 0.0, 0.0),
        }
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
}
)usda";
        }

        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);

        Scene scene;
        usd_vk::SceneLoadOptions opts{};
        opts.initialTimeCode = 1.0;
        REQUIRE(scene.load(sceneFile.string(), opts));

        h.renderer.setScene(&scene);
        h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 3.2f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        h.activeFovY = 45.0f;
        h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);
        h.renderer.setDebugView(usd_vk::DebugView::DirectLighting);

        // Warm up frame 1 (cold load)
        h.renderFrames(2, 0.0f);

        auto meanCenterLuminance = [&]() -> double {
            uint32_t w = 0u, hgt = 0u;
            std::vector<float> hdr;
            REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdr));
            double sum = 0.0;
            uint32_t cnt = 0u;
            for (uint32_t y = hgt / 3u; y < (hgt * 2u) / 3u; ++y) {
                for (uint32_t x = w / 3u; x < (w * 2u) / 3u; ++x) {
                    const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
                    sum += 0.2126 * hdr[idx + 0u] + 0.7152 * hdr[idx + 1u] + 0.0722 * hdr[idx + 2u];
                    ++cnt;
                }
            }
            REQUIRE(cnt > 0u);
            return sum / static_cast<double>(cnt);
        };

        // Step 1 -> 2: MovingWall moves (creates pending GPU transform motion), Sun stays at 1.0
        const uint64_t lightUpBeforeStep2 = h.renderer.getGIStats().lightUploadCount;
        REQUIRE(scene.setTimeCode(2.0));
        REQUIRE(h.renderer.render(h.context, 0.04f));
        REQUIRE(h.renderer.getGIStats().lightUploadCount == lightUpBeforeStep2);
        const double lumDim = meanCenterLuminance();
        REQUIRE(lumDim > 0.01);

        // Clear CPU pending transform velocity WITHOUT bumping m_transformRevision, then step 2 -> 3
        // where MovingWall rests (transformRevision UNCHANGED!) while Sun jumps 1.0 -> 10.0 (lightRevision +1!)
        (void)scene.clearTransformMotionHistory(/*suppressDynamicVertexMotion=*/false);
        const uint64_t xfRev2 = scene.getTransformRevision();
        const uint64_t lightRev2 = scene.getLightRevision();
        REQUIRE(scene.setTimeCode(3.0));
        REQUIRE(scene.getTransformRevision() == xfRev2);
        REQUIRE(scene.getLightRevision() == lightRev2 + 1u);

        const uint64_t waitIdleBefore3 = h.context.getWaitIdleCount();
        const uint64_t singleTimeBefore3 = h.context.getSingleTimeSubmitCount();
        const auto statsBefore3 = h.renderer.getGIStats();

        // Single frame 3 MUST simultaneously flush resting motion (0 TLAS rebuild!) AND upload the new light!
        REQUIRE(h.renderer.render(h.context, 0.08f));

        const auto statsAfter3 = h.renderer.getGIStats();
        REQUIRE(h.context.getWaitIdleCount() == waitIdleBefore3);
        REQUIRE(h.context.getSingleTimeSubmitCount() == singleTimeBefore3);
        REQUIRE(statsAfter3.tlasAllocationCount == statsBefore3.tlasAllocationCount);
        REQUIRE(statsAfter3.tlasInPlaceRebuildCount == statsBefore3.tlasInPlaceRebuildCount); // ZERO TLAS rebuild!
        REQUIRE(statsAfter3.lightUploadCount == statsBefore3.lightUploadCount + 1u);          // Light NOT dropped!

        // Let direct denoiser/capture converge on frame 3's bright light and confirm real HDR brightness jump!
        h.renderFrames(4, 0.12f);
        const double lumBright = meanCenterLuminance();
        REQUIRE(lumBright > lumDim * 2.5);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }

    // --- Part D: markDeviceLost() clean Renderer::render() early exit ---
    {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);

        Scene scene;
        REQUIRE(scene.load(spinningCube));
        h.renderer.setScene(&scene);
        h.applySceneCamera(scene, 0);
        REQUIRE(h.renderer.render(h.context, 0.0f));

        h.context.markDeviceLost("Test 34D synthetic device lost");
        REQUIRE(h.context.isDeviceLost());
        REQUIRE_FALSE(h.renderer.render(h.context, 0.04f));
        h.renderer.cleanup(h.context);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}

TEST_CASE("Test 35 (Issue #2C): Free-slot light texture refresh, discard rollback (SubMeshRef + GPU skinning), "
          "starvation-free multi-prototype BLAS rebuilds, animated resize/minimize & >64 capacity growth",
          "[lumen_gi][issue2][stability][VulkanGPUTests]") {
    auto writeTinyTga = [](const std::filesystem::path& path, uint8_t r, uint8_t g, uint8_t b) {
        std::ofstream ofs(path, std::ios::binary);
        REQUIRE(ofs.good());
        const uint8_t hdr[18] = {0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 2, 0, 24, 0};
        ofs.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
        const uint8_t px[3] = {b, g, r};
        for (int i = 0; i < 4; ++i) {
            ofs.write(reinterpret_cast<const char*>(px), sizeof(px));
        }
        REQUIRE(ofs.good());
    };

    auto submitBridgePending = [](VulkanContext& ctx, usd_vk::SceneGpuBridge& bridge, uint32_t slot) {
        auto scope = ctx.acquireSingleTimeCommands();
        REQUIRE(static_cast<bool>(scope));
        bridge.recordPendingFrameUpdates(scope.get(), ctx, slot);
        REQUIRE(scope.submitAndWait());
        bridge.commitPendingFrameUpdates();
    };

    // --- Part A: Recycled free-slot light texture MUST still mark bindlessTexturesDirty + descriptorsDirty ---
    {
        ScopedTempDir tmp("issue2_freeslot_light_tex");
        const auto texA = tmp.dir / "light_a.tga";
        const auto texB = tmp.dir / "light_b.tga";
        const auto texC = tmp.dir / "light_c.tga";
        const auto texMat = tmp.dir / "mat_keep.tga";
        writeTinyTga(texA, 255, 32, 32);
        writeTinyTga(texB, 32, 255, 32);
        writeTinyTga(texC, 32, 32, 255);
        writeTinyTga(texMat, 200, 200, 200);

        const auto sceneFile = tmp.dir / "light_tex_swap.usda";
        {
            std::ofstream ofs(sceneFile);
            REQUIRE(ofs.good());
            ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    startTimeCode = 1
    endTimeCode = 3
    timeCodesPerSecond = 24
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def Scope "Looks" {
        def Material "MatKeep" {
            token outputs:surface.connect = </World/Looks/MatKeep/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor.connect = </World/Looks/MatKeep/Tex.outputs:rgb>
                float inputs:roughness = 0.6
                token outputs:surface
            }
            def Shader "Tex" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @mat_keep.tga@
                float2 inputs:st.connect = </World/Looks/MatKeep/ST.outputs:result>
                color3f outputs:rgb
            }
            def Shader "ST" {
                uniform token info:id = "UsdPrimvarReader_float2"
                token inputs:varname = "st"
                float2 outputs:result
            }
        }
    }
    def RectLight "AnimArea" {
        color3f inputs:color = (1.0, 1.0, 1.0)
        float inputs:intensity = 5.0
        float inputs:width = 1.0
        float inputs:height = 1.0
        asset inputs:texture:file.timeSamples = {
            1: @light_a.tga@,
            2: @light_b.tga@,
            3: @light_c.tga@,
        }
        double3 xformOp:translate = (0.0, 2.0, 0.0)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
    def RectLight "KeepB" {
        color3f inputs:color = (1.0, 1.0, 1.0)
        float inputs:intensity = 1.0
        float inputs:width = 1.0
        float inputs:height = 1.0
        asset inputs:texture:file = @light_b.tga@
        double3 xformOp:translate = (2.0, 2.0, 0.0)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
    def Mesh "Floor" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/MatKeep>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1, 0, -1), (1, 0, -1), (1, 0, 1), (-1, 0, 1)]
        normal3f[] normals = [(0, 1, 0), (0, 1, 0), (0, 1, 0), (0, 1, 0)] (interpolation = "vertex")
        texCoord2f[] primvars:st = [(0, 0), (1, 0), (1, 1), (0, 1)] (interpolation = "vertex")
    }
}
)usda";
        }

        usd_vk::test::ScopedVulkanTestContext fx(320, 240, /*enableValidation=*/true, "Issue2FreeSlotTex");
        SKIP_IF_NO_DISPLAY(fx);
        REQUIRE(fx.ready());

        usd_vk::SceneGpuBridge bridge;
        REQUIRE(bridge.initialize(fx.context, /*enableRT=*/false));

        Scene scene;
        usd_vk::SceneLoadOptions opts{};
        opts.initialTimeCode = 1.0;
        REQUIRE(scene.load(sceneFile.string(), opts));

        // Cold load at tc=1: loads mat_keep (slot N), light_a (slot N+1), light_b (slot N+2)
        (void)bridge.syncScene(fx.context, &scene);
        const size_t countAt1 = bridge.getTextureManager().getTextureCount();
        REQUIRE(countAt1 >= 7u);

        // Step to tc=2: AnimArea switches light_a -> light_b; light_a (non-trailing slot!) is evicted into m_freeSlots!
        REQUIRE(scene.setTimeCode(2.0));
        const auto flags2 = bridge.syncSceneForFrame(fx.context, &scene, 0u);
        REQUIRE(flags2.bindlessTexturesDirty);
        REQUIRE(flags2.descriptorsDirty);
        submitBridgePending(fx.context, bridge, 0u);

        const size_t countAt2 = bridge.getTextureManager().getTextureCount();
        const uint64_t mutRevAt2 = bridge.getTextureManager().getMutationRevision();
        REQUIRE(countAt2 == countAt1); // Non-trailing hole stays in m_freeSlots!

        // Step to tc=3: AnimArea loads light_c INTO the recycled free slot (getTextureCount() UNCHANGED, 0 evictions!)
        REQUIRE(scene.setTimeCode(3.0));
        const auto flags3 = bridge.syncSceneForFrame(fx.context, &scene, 1u);
        REQUIRE(bridge.getTextureManager().getTextureCount() == countAt2);
        REQUIRE(bridge.getTextureManager().getMutationRevision() > mutRevAt2);
        REQUIRE(flags3.bindlessTexturesDirty);
        REQUIRE(flags3.descriptorsDirty);
        submitBridgePending(fx.context, bridge, 1u);

        bridge.cleanup(fx.context);
        REQUIRE(fx.context.getValidationErrorCount() == 0u);
    }

    // --- Part B: discardPendingFrameUpdates() rollback preserves SubMeshRef upload & initial GPU skinning ---
    {
        ScopedTempDir tmp("issue2_discard_rollback");
        const auto swapSceneFile = tmp.dir / "swap_vis.usda";
        {
            std::ofstream ofs(swapSceneFile);
            REQUIRE(ofs.good());
            ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def Scope "Looks" {
        def Material "MatA" {
            token outputs:surface.connect = </World/Looks/MatA/P.outputs:surface>
            def Shader "P" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.9, 0.1, 0.1)
                token outputs:surface
            }
        }
        def Material "MatB" {
            token outputs:surface.connect = </World/Looks/MatB/P.outputs:surface>
            def Shader "P" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.1, 0.9, 0.1)
                token outputs:surface
            }
        }
    }
    def Mesh "MeshA" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/MatA>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1, -1, 0), (0, -1, 0), (0, 1, 0), (-1, 1, 0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
    def Mesh "MeshB" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        rel material:binding = </World/Looks/MatB>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(0, -1, 0), (1, -1, 0), (1, 1, 0), (0, 1, 0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
}
)usda";
        }

        usd_vk::test::ScopedVulkanTestContext fx(320, 240, /*enableValidation=*/true, "Issue2DiscardRollback");
        SKIP_IF_NO_DISPLAY(fx);
        REQUIRE(fx.ready());

        auto readFirstSubMeshRef = [&](vk::Buffer subMeshBuf) -> usd_vk::GpuSubMeshRef {
            usd_vk::VulkanBuffer staging;
            REQUIRE(staging.createVma(fx.context, sizeof(usd_vk::GpuSubMeshRef), vk::BufferUsageFlagBits::eTransferDst,
                                      VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                      vk::MemoryPropertyFlagBits::eHostVisible));
            {
                auto scope = fx.context.acquireSingleTimeCommands();
                REQUIRE(static_cast<bool>(scope));
                vk::BufferCopy copy{0u, 0u, sizeof(usd_vk::GpuSubMeshRef)};
                scope.get().copyBuffer(subMeshBuf, staging.getBuffer(), 1u, &copy);
                REQUIRE(scope.submitAndWait());
            }
            (void)vmaInvalidateAllocation(fx.context.getVmaAllocator(), staging.getAllocation(), 0u,
                                          sizeof(usd_vk::GpuSubMeshRef));
            usd_vk::GpuSubMeshRef out{};
            std::memcpy(&out, staging.getMappedData(), sizeof(out));
            staging.cleanup(fx.context);
            return out;
        };

        usd_vk::SceneGpuBridge bridge;
        REQUIRE(bridge.initialize(fx.context, /*enableRT=*/true));

        Scene scene;
        REQUIRE(scene.load(swapSceneFile.string()));
        (void)bridge.syncScene(fx.context, &scene);

        // Hide MeshB so GPU has exactly 1 visible submesh (MeshA, materialIndex == matA)
        REQUIRE(scene.setPrimVisible("/World/MeshB", false));
        (void)bridge.syncSceneForFrame(fx.context, &scene, 0u);
        submitBridgePending(fx.context, bridge, 0u);
        const usd_vk::GpuSubMeshRef refA = readFirstSubMeshRef(bridge.getSubMeshRefBuffer());

        // Equal-submesh-count swap: hide MeshA, show MeshB (subMeshRef count remains 1!)
        REQUIRE(scene.setPrimVisible("/World/MeshA", false));
        REQUIRE(scene.setPrimVisible("/World/MeshB", true));

        // First attempt is DISCARDED before submission -> GPU still has MeshA's SubMeshRef
        (void)bridge.syncSceneForFrame(fx.context, &scene, 1u);
        bridge.discardPendingFrameUpdates();
        const usd_vk::GpuSubMeshRef refAfterDiscard = readFirstSubMeshRef(bridge.getSubMeshRefBuffer());
        REQUIRE(refAfterDiscard.materialIndex == refA.materialIndex);

        // Retry MUST still detect mappingDiffersFromGpu and upload MeshB's SubMeshRef!
        (void)bridge.syncSceneForFrame(fx.context, &scene, 1u);
        submitBridgePending(fx.context, bridge, 1u);
        const usd_vk::GpuSubMeshRef refB = readFirstSubMeshRef(bridge.getSubMeshRefBuffer());
        REQUIRE(refB.materialIndex != refA.materialIndex);

        // Initial cold-load GPU skinning survives record + discardPendingFrameUpdates(), AND standalone syncScene()
        // never double-runs GPU skinning!
        Scene skelScene;
        skelScene.setGpuSkinningEnabled(true);
        REQUIRE(skelScene.load(scenePath("walk_cycle.usda").string()));
        bridge.setGpuSkinningEnabled(true);
        (void)bridge.syncScene(fx.context, &skelScene);
        REQUIRE(bridge.hasPendingGpuSkinning());

        // Record initial skinning, then discard (simulate failed queue submit) -> must stay armed!
        {
            auto scope = fx.context.acquireSingleTimeCommands();
            REQUIRE(static_cast<bool>(scope));
            bridge.recordPendingFrameUpdates(scope.get(), fx.context, 0u);
            scope.discard();
            bridge.discardPendingFrameUpdates();
        }
        REQUIRE(bridge.hasPendingGpuSkinning());

        // Commit initial skinning cleanly -> now cleared
        submitBridgePending(fx.context, bridge, 0u);
        REQUIRE_FALSE(bridge.hasPendingGpuSkinning());

        // Standalone syncScene() on animated GPU-skinned frame preserves pendingGpuSkinning without pre-refitting BLAS
        const uint64_t refitsBefore = bridge.getAccelStructures().getBlasRefitCount();
        REQUIRE(skelScene.updateAnimationAtTimeCode(4.0));
        (void)bridge.syncScene(fx.context, &skelScene);
        REQUIRE(bridge.hasPendingGpuSkinning());
        REQUIRE(bridge.getAccelStructures().getBlasRefitCount() == refitsBefore);

        bridge.cleanup(fx.context);
        REQUIRE(fx.context.getValidationErrorCount() == 0u);
    }

    // --- Part C: Multi-prototype (6 dynamic geocaches, interval=2) starvation-free BLAS clean rebuilds ---
    {
        ScopedTempDir tmp("issue2_blas_fairness");
        const auto dynSceneFile = tmp.dir / "six_dyn_quads.usda";
        {
            std::ofstream ofs(dynSceneFile);
            REQUIRE(ofs.good());
            ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    startTimeCode = 1
    endTimeCode = 20
    timeCodesPerSecond = 24
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def DistantLight "Sun" {
        color3f inputs:color = (1.0, 0.96, 0.9)
        float inputs:intensity = 3.0
        bool inputs:normalize = true
        float3 xformOp:rotateXYZ = (-35, 25, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }
)usda";
            for (int p = 0; p < 6; ++p) {
                const double xoff = (static_cast<double>(p) - 2.5) * 0.8;
                ofs << "    def Mesh \"Dyn_" << p << "\" {\n"
                    << "        int[] faceVertexCounts = [4]\n"
                    << "        int[] faceVertexIndices = [0, 1, 2, 3]\n"
                    << "        point3f[] points.timeSamples = {\n";
                for (int f = 1; f <= 20; ++f) {
                    const double dy = 0.04 * static_cast<double>((f + p) % 9);
                    ofs << "            " << f << ": [(" << (xoff - 0.25) << ", " << (-0.25 + dy) << ", 0), ("
                        << (xoff + 0.25) << ", " << (-0.25 + dy) << ", 0), (" << (xoff + 0.25) << ", " << (0.25 + dy)
                        << ", 0), (" << (xoff - 0.25) << ", " << (0.25 + dy) << ", 0)],\n";
                }
                ofs << "        }\n"
                    << "        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] "
                       "(interpolation = \"vertex\")\n"
                    << "    }\n";
            }
            ofs << "}\n";
        }

        usd_vk::test::ScopedVulkanTestContext fx(320, 180, /*enableValidation=*/true, "Issue2BlasFairness");
        SKIP_IF_NO_DISPLAY(fx);
        REQUIRE(fx.ready());

        usd_vk::SceneGpuBridge bridge;
        REQUIRE(bridge.initialize(fx.context, /*enableRT=*/true));

        Scene scene;
        REQUIRE(scene.load(dynSceneFile.string()));
        (void)bridge.syncScene(fx.context, &scene);
        bridge.setPeriodicBlasRebuildInterval(2u); // 6 prototypes > 2/frame * 2 interval -> exposes starvation!

        std::array<bool, 6> rebuiltAtLeastOnce{};
        const uint64_t cleanStart = bridge.getAccelStructures().getBlasPeriodicRebuildCount();
        for (int f = 2; f <= 14; ++f) {
            REQUIRE(scene.updateAnimationAtTimeCode(static_cast<double>(f)));
            (void)bridge.syncSceneForFrame(fx.context, &scene, static_cast<uint32_t>(f & 1));
            const uint64_t cleanBeforeFrame = bridge.getAccelStructures().getBlasPeriodicRebuildCount();
            submitBridgePending(fx.context, bridge, static_cast<uint32_t>(f & 1));
            const uint64_t cleanDelta = bridge.getAccelStructures().getBlasPeriodicRebuildCount() - cleanBeforeFrame;
            REQUIRE(cleanDelta <= 2u); // Strict 2-per-frame rebuild budget never exceeded!
            for (uint32_t pid = 0u; pid < 6u; ++pid) {
                if (bridge.getAccelStructures().getPrototypeBlasRefitCount(pid) == 0u) {
                    rebuiltAtLeastOnce[pid] = true;
                }
            }
        }

        if (bridge.isRayTracingActive()) {
            REQUIRE(bridge.getAccelStructures().getBlasPeriodicRebuildCount() >= cleanStart + 12u);
            for (uint32_t pid = 0u; pid < 6u; ++pid) {
                // Every single prototype (including high IDs 4 & 5!) MUST have received a clean BLAS rebuild
                REQUIRE(rebuiltAtLeastOnce[pid]);
                REQUIRE(bridge.getAccelStructures().getPrototypeBlasRefitCount(pid) <= 4u);
            }
        } else {
            REQUIRE(bridge.getAccelStructures().getBlasPeriodicRebuildCount() == cleanStart);
        }

        bridge.cleanup(fx.context);
        REQUIRE(fx.context.getValidationErrorCount() == 0u);
    }

    // --- Part D: Simultaneous animated geocache + swapchain resize/0x0 minimize + >64 instance capacity growth ---
    {
        ScopedTempDir tmp("issue2_resize_and_grow");
        const auto growSceneFile = tmp.dir / "resize_grow.usda";
        {
            std::ofstream ofs(growSceneFile);
            REQUIRE(ofs.good());
            ofs << R"usda(#usda 1.0
(
    defaultPrim = "World"
    startTimeCode = 1
    endTimeCode = 10
    timeCodesPerSecond = 24
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World" {
    def DistantLight "Sun" {
        color3f inputs:color = (1.0, 0.96, 0.9)
        float inputs:intensity = 3.0
        bool inputs:normalize = true
        float3 xformOp:rotateXYZ = (-35, 25, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }
    def Mesh "HeroDeformer" {
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points.timeSamples = {
            1: [(-0.5, -0.5, 0.2), (0.5, -0.5, 0.2), (0.5, 0.5, 0.2), (-0.5, 0.5, 0.2)],
            5: [(-0.6, -0.4, 0.2), (0.6, -0.4, 0.2), (0.6, 0.6, 0.2), (-0.6, 0.6, 0.2)],
            10: [(-0.4, -0.6, 0.2), (0.4, -0.6, 0.2), (0.4, 0.4, 0.2), (-0.4, 0.4, 0.2)],
        }
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
    def Xform "ExtraBatch" {
)usda";
            for (int i = 0; i < 72; ++i) {
                const int col = (i % 9) - 4;
                const int row = (i / 9) - 4;
                const double x = static_cast<double>(col) * 0.25;
                const double y = static_cast<double>(row) * 0.25;
                ofs << "        def Mesh \"Tile_" << i << "\" {\n"
                    << "            int[] faceVertexCounts = [4]\n"
                    << "            int[] faceVertexIndices = [0, 1, 2, 3]\n"
                    << "            point3f[] points = [(" << (x - 0.08) << ", " << (y - 0.08) << ", -0.3), ("
                    << (x + 0.08) << ", " << (y - 0.08) << ", -0.3), (" << (x + 0.08) << ", " << (y + 0.08)
                    << ", -0.3), (" << (x - 0.08) << ", " << (y + 0.08) << ", -0.3)]\n"
                    << "            normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] "
                       "(interpolation = \"vertex\")\n"
                    << "        }\n";
            }
            ofs << "    }\n}\n";
        }

        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);

        Scene scene;
        REQUIRE(scene.load(growSceneFile.string()));
        // Start with only HeroDeformer visible (1 instance <= 64 headroom) before cold sync
        REQUIRE(scene.setPrimVisible("/World/ExtraBatch", false));
        h.renderer.setScene(&scene);
        h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 3.0f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        h.renderFrames(2, 0.0f);
        REQUIRE(h.renderer.getGIStats().instanceCount == 1u);

        // Animate geocache + simultaneous 0x0 minimize + restore (full recreateSwapchain + LumenGIPipeline::resize)
        REQUIRE(scene.updateAnimationAtTimeCode(3.0));
        h.renderer.notifyFramebufferResized(0u, 0u);
        REQUIRE(h.renderer.render(h.context, 0.12f)); // Minimized skip

        REQUIRE(scene.updateAnimationAtTimeCode(5.0));
        h.renderer.notifyFramebufferResized(320u, 180u);
        REQUIRE(h.renderer.render(h.context, 0.20f));

        // Unhide all 72 extra instances -> grows across 64-instance capacity headroom in SSBOs, TLAS & Culler!
        REQUIRE(scene.setPrimVisible("/World/ExtraBatch", true));
        REQUIRE(scene.updateAnimationAtTimeCode(7.0));
        REQUIRE(h.renderer.render(h.context, 0.28f));
        REQUIRE(h.renderer.getGIStats().instanceCount == 73u);

        // Animate further + second swapchain recreate while all 73 instances + dynamic geocache are active
        REQUIRE(scene.updateAnimationAtTimeCode(9.0));
        h.renderer.notifyFramebufferResized(320u, 180u);
        REQUIRE(h.renderer.render(h.context, 0.36f));

        uint32_t capW = 0u, capH = 0u;
        std::vector<uint8_t> capRgba;
        REQUIRE(h.renderer.captureTonemappedRGBA8(h.context, capW, capH, capRgba));
        REQUIRE(capW == 320u);
        REQUIRE(capH == 180u);
        REQUIRE(capRgba.size() == static_cast<size_t>(capW) * capH * 4u);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}

// ============================================================================
// Test 36 (Issue #6): Compact-viewport (798x448) Native TAA Floor, Glossy
// Dual-Layer Button Eye Specular Catchlights & Zero Grazing-Rim Auto-Fuzz Lift
// ============================================================================

TEST_CASE("Test 36 (Issue #6): Compact 798x448 Native TAA floor, dual-layer button eye catchlights & zero "
          "glossy-silhouette auto-fuzz",
          "[lumen_gi][taau][materials][issue6][VulkanGPUTests]") {
    ScopedTempDir tmp("issue6_eye_taau");
    const std::filesystem::path sceneFile = tmp.dir / "button_eye_closeup.usda";

    auto writeUvSphere = [](std::ofstream& ofs, const char* name, const char* matPath, float radius,
                            const glm::vec3& center, bool isOuterShell) {
        constexpr int kLat = 16;
        constexpr int kLon = 24;
        ofs << "    def Mesh \"" << name << "\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
            << "        rel material:binding = <" << matPath << ">\n";
        if (isOuterShell) {
            ofs << "        token primvars:glimpse:mode:shadow = \"transparent\"\n"
                << "        float[] primvars:displayOpacity = [0.84] (interpolation = \"constant\")\n";
        }
        std::vector<glm::vec3> pts;
        for (int y = 0; y <= kLat; ++y) {
            const float phi = 3.14159265f * static_cast<float>(y) / static_cast<float>(kLat);
            for (int x = 0; x <= kLon; ++x) {
                const float theta = 2.0f * 3.14159265f * static_cast<float>(x) / static_cast<float>(kLon);
                pts.emplace_back(center.x + radius * std::sin(phi) * std::cos(theta), center.y + radius * std::cos(phi),
                                 center.z + radius * std::sin(phi) * std::sin(theta));
            }
        }
        const int numFaces = kLat * kLon;
        ofs << "        int[] faceVertexCounts = [";
        for (int f = 0; f < numFaces; ++f) {
            ofs << (f > 0 ? ", " : "") << "4";
        }
        ofs << "]\n        int[] faceVertexIndices = [";
        bool firstIdx = true;
        for (int y = 0; y < kLat; ++y) {
            for (int x = 0; x < kLon; ++x) {
                const int i0 = y * (kLon + 1) + x;
                const int i1 = i0 + 1;
                const int i2 = i0 + (kLon + 1) + 1;
                const int i3 = i0 + (kLon + 1);
                ofs << (firstIdx ? "" : ", ") << i0 << ", " << i3 << ", " << i2 << ", " << i1;
                firstIdx = false;
            }
        }
        ofs << "]\n        point3f[] points = [";
        for (size_t i = 0; i < pts.size(); ++i) {
            ofs << (i > 0 ? ", " : "") << "(" << pts[i].x << ", " << pts[i].y << ", " << pts[i].z << ")";
        }
        ofs << "]\n    }\n\n";
    };

    // Build a smooth spherical dual-layer button eye (outer transparent shell with
    // primvars:glimpse:mode:shadow="transparent" + constant displayOpacity=[0.84] over
    // a dark inner button sharing the same UsdPreviewSurface) plus a bright overhead key light.
    {
        std::ofstream ofs(sceneFile);
        ofs << "#usda 1.0\n"
               "(\n"
               "    defaultPrim = \"World\"\n"
               "    metersPerUnit = 1.0\n"
               "    upAxis = \"Y\"\n"
               ")\n\n"
               "def Xform \"World\" {\n"
               "    def Scope \"Looks\" {\n"
               "        def Material \"Mat_SharedButtonBody\" {\n"
               "            token outputs:surface.connect = "
               "</World/Looks/Mat_SharedButtonBody/Preview.outputs:surface>\n"
               "            def Shader \"Preview\" {\n"
               "                uniform token info:id = \"UsdPreviewSurface\"\n"
               "                color3f inputs:diffuseColor = (0.08, 0.08, 0.08)\n"
               "                float inputs:metallic = 0.0\n"
               "                float inputs:roughness = 0.002\n"
               "                float inputs:ior = 1.35\n"
               "                token outputs:surface\n"
               "            }\n"
               "        }\n"
               "        def Material \"Mat_Backdrop\" {\n"
               "            token outputs:surface.connect = </World/Looks/Mat_Backdrop/Preview.outputs:surface>\n"
               "            def Shader \"Preview\" {\n"
               "                uniform token info:id = \"UsdPreviewSurface\"\n"
               "                color3f inputs:diffuseColor = (0.65, 0.63, 0.60)\n"
               "                float inputs:roughness = 0.85\n"
               "                token outputs:surface\n"
               "            }\n"
               "        }\n"
               "    }\n\n"
               "    def Mesh \"Backdrop\" (prepend apiSchemas = [\"MaterialBindingAPI\"]) {\n"
               "        uniform token subdivisionScheme = \"none\"\n"
               "        rel material:binding = </World/Looks/Mat_Backdrop>\n"
               "        int[] faceVertexCounts = [4]\n"
               "        int[] faceVertexIndices = [0, 1, 2, 3]\n"
               "        point3f[] points = [(-4, -4, -1.0), (4, -4, -1.0), (4, 4, -1.0), (-4, 4, -1.0)]\n"
               "        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "
               "\"vertex\")\n"
               "    }\n\n";

        writeUvSphere(ofs, "EyeOuterShell", "/World/Looks/Mat_SharedButtonBody", 0.32f, glm::vec3(0.0f), true);
        writeUvSphere(ofs, "EyeInnerPart", "/World/Looks/Mat_SharedButtonBody", 0.28f, glm::vec3(0.0f), false);

        ofs << "    def RectLight \"KeySkylight\" {\n"
               "        float inputs:intensity = 45.0\n"
               "        float inputs:width = 1.2\n"
               "        float inputs:height = 1.2\n"
               "        color3f inputs:color = (1.0, 0.98, 0.94)\n"
               "        double3 xformOp:translate = (0.7, 0.9, 1.8)\n"
               "        float3 xformOp:rotateXYZ = (-25, 22, 0)\n"
               "        uniform token[] xformOpOrder = [\"xformOp:translate\", \"xformOp:rotateXYZ\"]\n"
               "    }\n"
               "    def DomeLight \"WorkshopDome\" {\n"
               "        float inputs:intensity = 0.25\n"
               "        color3f inputs:color = (0.75, 0.72, 0.68)\n"
               "    }\n"
               "}\n";
    }

    auto runCheck = [&](bool forceDisableRT) -> bool {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, forceDisableRT, 798u, 448u);

        Scene scene;
        REQUIRE(scene.load(sceneFile.string()));
        h.renderer.setScene(&scene);
        h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 1.9f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        h.activeFovY = 35.0f;
        h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);
        h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::BuiltinTAAU, 0.67f, 0.25f, true});
        h.renderer.setDebugView(usd_vk::DebugView::Final);
        h.renderer.resetTemporalHistory();
        h.renderFrames(16, 0.0f);

        // 1. Verify compact-viewport 798x448 @ 0.67x engages 1.0x Native TAA floor (798x448)
        REQUIRE(h.renderer.isUpscalerActive());
        const vk::Extent2D internalExt = h.renderer.getInternalRenderExtent();
        REQUIRE(internalExt.width == 798u);
        REQUIRE(internalExt.height == 448u);

        uint32_t w = 0u, hgt = 0u;
        std::vector<float> hdr;
        REQUIRE(h.renderer.captureLinearHDR(h.context, w, hgt, hdr));
        REQUIRE(w == 798u);
        REQUIRE(hgt == 448u);

        // 2. Sample the button eye sphere disc in the center of the viewport:
        //    dark glossy resin body (low median) + crisp clustered catchlight (top-10 mean)
        const uint32_t cx = w / 2u;
        const uint32_t cy = hgt / 2u;
        const uint32_t rPx = 80u;
        std::vector<float> eyeLums;
        eyeLums.reserve((2u * rPx + 1u) * (2u * rPx + 1u));
        uint32_t nonFinite = 0u;
        for (uint32_t y = cy - rPx; y <= cy + rPx; ++y) {
            for (uint32_t x = cx - rPx; x <= cx + rPx; ++x) {
                const int dx = static_cast<int>(x) - static_cast<int>(cx);
                const int dy = static_cast<int>(y) - static_cast<int>(cy);
                if (dx * dx + dy * dy > static_cast<int>(rPx * rPx)) {
                    continue;
                }
                const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
                const float r = hdr[idx + 0u];
                const float g = hdr[idx + 1u];
                const float b = hdr[idx + 2u];
                if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
                    ++nonFinite;
                    continue;
                }
                eyeLums.push_back(0.2126f * r + 0.7152f * g + 0.0722f * b);
            }
        }
        REQUIRE(nonFinite == 0u);
        REQUIRE(eyeLums.size() > 1000u);
        std::sort(eyeLums.begin(), eyeLums.end());
        const float medLum = eyeLums[eyeLums.size() / 2u];
        const size_t topK = std::min<size_t>(10u, eyeLums.size());
        double topSum = 0.0;
        for (size_t i = eyeLums.size() - topK; i < eyeLums.size(); ++i) {
            topSum += static_cast<double>(eyeLums[i]);
        }
        const float topMeanLum = static_cast<float>(topSum / static_cast<double>(topK));
        const bool rtActive = h.renderer.isRayTracingActive();
        SPDLOG_INFO("Test 36 (RT={}): internal={}x{}, eye medLum={:.4f}, top10MeanLum={:.4f}, contrast={:.2f}x",
                    rtActive ? "ON" : "OFF", internalExt.width, internalExt.height, medLum, topMeanLum,
                    topMeanLum / std::max(medLum, 1e-4f));

        // Dark glossy resin button (NOT cloudy grey matte) + bright clustered specular catchlight!
        // RT path also refracts EyeInnerPart cleanly (non-black medLum > 0.005).
        REQUIRE(medLum < 0.25f);
        REQUIRE(medLum > (rtActive ? 0.005f : 0.0005f));
        REQUIRE(topMeanLum > 0.65f);
        REQUIRE(topMeanLum > medLum * 4.0f);
        REQUIRE(h.context.getValidationErrorCount() == 0u);
        return h.context.supportsRayTracing();
    };

    const bool rtSupported = runCheck(/*forceDisableRT=*/false);
    if (rtSupported) {
        (void)runCheck(/*forceDisableRT=*/true);
    }

    // 3. Opaque glossy dark sphere (r = 0.02) on a GI_MAT_FLAG_FUZZ_TINT_ALBEDO material must exhibit
    //    ZERO grazing-rim auto-fuzz lift at high-curvature silhouettes (nVar > 0.05) where specular AA
    //    caps roughness at sqrt(0.02^2 + 0.18) ~= 0.425 (strictly below evalAutoFuzzWeight onset 0.45).
    auto writeSingleGlossySphereScene = [&](const std::filesystem::path& path, const char* matName,
                                            const char* meshName) {
        std::ofstream ofs(path);
        const std::string matPath = std::string("/World/Looks/") + matName;
        ofs << "#usda 1.0\n"
               "(\n"
               "    defaultPrim = \"World\"\n"
               "    metersPerUnit = 1.0\n"
               "    upAxis = \"Y\"\n"
               ")\n\n"
               "def Xform \"World\" {\n"
               "    def Scope \"Looks\" {\n"
               "        def Material \""
            << matName << "\" {\n"
            << "            token outputs:surface.connect = <" << matPath
            << "/Preview.outputs:surface>\n"
               "            def Shader \"Preview\" {\n"
               "                uniform token info:id = \"UsdPreviewSurface\"\n"
               "                color3f inputs:diffuseColor = (0.04, 0.04, 0.04)\n"
               "                float inputs:metallic = 0.0\n"
               "                float inputs:roughness = 0.02\n"
               "                float inputs:ior = 1.5\n"
               "                token outputs:surface\n"
               "            }\n"
               "        }\n"
               "    }\n\n";
        writeUvSphere(ofs, meshName, matPath.c_str(), 0.22f, glm::vec3(0.0f), false);
        ofs << "    def DomeLight \"UniformDome\" {\n"
               "        float inputs:intensity = 2.0\n"
               "        color3f inputs:color = (1.0, 1.0, 1.0)\n"
               "    }\n"
               "}\n";
    };

    const std::filesystem::path plainSphereFile = tmp.dir / "glossy_silhouette_plain.usda";
    const std::filesystem::path furSphereFile = tmp.dir / "glossy_silhouette_fur.usda";
    writeSingleGlossySphereScene(plainSphereFile, "Mat_PlainDarkGlossy", "PlainGlossySphere");
    writeSingleGlossySphereScene(furSphereFile, "Mat_FurDarkGlossy", "FurHintGlossySphere");

    auto measureCenteredSilhouette = [&](const std::filesystem::path& usdPath, float& outMaxRimRough,
                                         size_t& outRimPxCount) -> float {
        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 640u, 360u);

        Scene scene;
        REQUIRE(scene.load(usdPath.string()));
        h.renderer.setScene(&scene);
        h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 2.6f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        h.activeFovY = 35.0f;
        h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);
        h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::None, 1.0f, 0.25f, false});

        // Inspect G-Buffer RoughnessMetallic to confirm specular AA lifted silhouette roughness
        // above 0.25 (old buggy fuzz onset) while staying strictly below 0.45 (evalAutoFuzzWeight onset).
        h.renderer.setDebugView(usd_vk::DebugView::RoughnessMetallic);
        h.renderer.resetTemporalHistory();
        h.renderFrames(4, 0.0f);

        uint32_t rw = 0u, rh = 0u;
        std::vector<float> roughHdr;
        REQUIRE(h.renderer.captureLinearHDR(h.context, rw, rh, roughHdr));
        REQUIRE(rw == 640u);
        REQUIRE(rh == 360u);

        std::vector<std::pair<uint32_t, uint32_t>> rimPx;
        outMaxRimRough = 0.0f;
        for (uint32_t y = 0u; y < rh; ++y) {
            for (uint32_t x = 0u; x < rw; ++x) {
                const float rVal = roughHdr[(static_cast<size_t>(y) * rw + x) * 4u];
                if (std::isfinite(rVal) && rVal > 0.25f) {
                    rimPx.emplace_back(x, y);
                    outMaxRimRough = std::max(outMaxRimRough, rVal);
                }
            }
        }
        outRimPxCount = rimPx.size();
        REQUIRE(outRimPxCount >= 40u);
        REQUIRE(outMaxRimRough > 0.28f);
        REQUIRE(outMaxRimRough < 0.44f);

        h.renderer.setDebugView(usd_vk::DebugView::Final);
        h.renderer.resetTemporalHistory();
        h.renderFrames(16, 0.0f);

        uint32_t fw = 0u, fh = 0u;
        std::vector<float> finalHdr;
        REQUIRE(h.renderer.captureLinearHDR(h.context, fw, fh, finalHdr));
        REQUIRE(fw == rw);
        REQUIRE(fh == rh);

        double sum = 0.0;
        for (const auto& [x, y] : rimPx) {
            const size_t idx = (static_cast<size_t>(y) * fw + x) * 4u;
            const float r = finalHdr[idx + 0u];
            const float g = finalHdr[idx + 1u];
            const float b = finalHdr[idx + 2u];
            REQUIRE(std::isfinite(r));
            REQUIRE(std::isfinite(g));
            REQUIRE(std::isfinite(b));
            sum += static_cast<double>(0.2126f * r + 0.7152f * g + 0.0722f * b);
        }
        REQUIRE(h.context.getValidationErrorCount() == 0u);
        return static_cast<float>(sum / static_cast<double>(rimPx.size()));
    };

    float plainMaxR = 0.0f;
    float furMaxR = 0.0f;
    size_t plainRimCount = 0u;
    size_t furRimCount = 0u;
    const float plainRimLum = measureCenteredSilhouette(plainSphereFile, plainMaxR, plainRimCount);
    const float furRimLum = measureCenteredSilhouette(furSphereFile, furMaxR, furRimCount);
    SPDLOG_INFO("Test 36 Silhouette Auto-Fuzz: plainRimPx={} (maxR={:.3f}, lum={:.4f}) vs furRimPx={} "
                "(maxR={:.3f}, lum={:.4f}), delta={:.5f}",
                plainRimCount, plainMaxR, plainRimLum, furRimCount, furMaxR, furRimLum, furRimLum - plainRimLum);
    REQUIRE(plainRimCount == furRimCount);
    REQUIRE(std::abs(furRimLum - plainRimLum) < 0.005f);

    // 4. P0 [B1]: Textured-metal transparent shell shader sync (G-Buffer + Lumen Gather/À-Trous +
    //    RT evaluateCandidateSurface). Left half (u < 0.5) has metallic=0.0 (dielectric glass -> transmits
    //    backdrop & sunlight); right half (u >= 0.5) has metallic=1.0 (opaque metal -> blocks transmission
    //    and casts a hard shadow with zero RT/G-Buffer desync).
    {
        const std::filesystem::path splitTexPath = tmp.dir / "metallic_split.tga";
        {
            std::ofstream ofs(splitTexPath, std::ios::binary);
            REQUIRE(ofs.good());
            const uint8_t hdr[18] = {0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 16, 0, 16, 0, 24, 0};
            ofs.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
            for (int y = 0; y < 16; ++y) {
                for (int x = 0; x < 16; ++x) {
                    const uint8_t v = (x < 8) ? 0u : 255u;
                    const uint8_t bgr[3] = {v, v, v};
                    ofs.write(reinterpret_cast<const char*>(bgr), sizeof(bgr));
                }
            }
            REQUIRE(ofs.good());
        }

        const char* kSplitMetalMatUsda = R"usda(
        def Material "Mat_SplitMetalShell" {
            token outputs:surface.connect = </World/Looks/Mat_SplitMetalShell/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.04, 0.04, 0.04)
                float inputs:metallic.connect = </World/Looks/Mat_SplitMetalShell/MetalTex.outputs:r>
                float inputs:roughness = 0.04
                float inputs:ior = 1.5
                token outputs:surface
            }
            def Shader "MetalTex" {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @metallic_split.tga@
                token inputs:sourceColorSpace = "raw"
                float2 inputs:st.connect = </World/Looks/Mat_SplitMetalShell/ST.outputs:result>
                float outputs:r
            }
            def Shader "ST" {
                uniform token info:id = "UsdPrimvarReader_float2"
                token inputs:varname = "st"
                float2 outputs:result
            }
        }
)usda";

        const std::filesystem::path primarySplitFile = tmp.dir / "split_metal_primary.usda";
        {
            std::ofstream ofs(primarySplitFile);
            ofs << "#usda 1.0\n(\n    defaultPrim = \"World\"\n    metersPerUnit = 1.0\n    upAxis = \"Y\"\n)\n"
                   "def Xform \"World\" {\n    def Scope \"Looks\" {\n"
                << kSplitMetalMatUsda << R"usda(
        def Material "Mat_GreenEmissive" {
            token outputs:surface.connect = </World/Looks/Mat_GreenEmissive/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.0, 0.0, 0.0)
                color3f inputs:emissiveColor = (0.0, 8.0, 0.0)
                float inputs:roughness = 1.0
                token outputs:surface
            }
        }
    }
    def Mesh "SplitQuad" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        uniform token subdivisionScheme = "none"
        rel material:binding = </World/Looks/Mat_SplitMetalShell>
        token primvars:glimpse:mode:shadow = "transparent"
        float[] primvars:displayOpacity = [0.20] (interpolation = "constant")
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-0.8, -0.5, 0.0), (0.8, -0.5, 0.0), (0.8, 0.5, 0.0), (-0.8, 0.5, 0.0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
        texCoord2f[] primvars:st = [(0, 0), (1, 0), (1, 1), (0, 1)] (interpolation = "vertex")
    }
    def Mesh "GreenEmissiveWall" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        uniform token subdivisionScheme = "none"
        rel material:binding = </World/Looks/Mat_GreenEmissive>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1.5, -1.0, -0.6), (1.5, -1.0, -0.6), (1.5, 1.0, -0.6), (-1.5, 1.0, -0.6)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
    }
    def DomeLight "DarkDome" {
        float inputs:intensity = 0.02
        color3f inputs:color = (1.0, 1.0, 1.0)
    }
}
)usda";
        }

        const std::filesystem::path shadowSplitFile = tmp.dir / "split_metal_shadow.usda";
        {
            std::ofstream ofs(shadowSplitFile);
            ofs << "#usda 1.0\n(\n    defaultPrim = \"World\"\n    metersPerUnit = 1.0\n    upAxis = \"Y\"\n)\n"
                   "def Xform \"World\" {\n    def Scope \"Looks\" {\n"
                << kSplitMetalMatUsda << R"usda(
        def Material "Mat_WhiteFloor" {
            token outputs:surface.connect = </World/Looks/Mat_WhiteFloor/Preview.outputs:surface>
            def Shader "Preview" {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.85, 0.85, 0.85)
                float inputs:roughness = 0.90
                token outputs:surface
            }
        }
    }
    def Mesh "SplitShadowCaster" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        uniform token subdivisionScheme = "none"
        rel material:binding = </World/Looks/Mat_SplitMetalShell>
        token primvars:glimpse:mode:shadow = "transparent"
        float[] primvars:displayOpacity = [0.20] (interpolation = "constant")
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1.2, 0.6, 1.0), (1.2, 0.6, 1.0), (1.2, 0.6, -1.0), (-1.2, 0.6, -1.0)]
        normal3f[] normals = [(0, -1, 0), (0, -1, 0), (0, -1, 0), (0, -1, 0)] (interpolation = "vertex")
        texCoord2f[] primvars:st = [(0, 0), (1, 0), (1, 1), (0, 1)] (interpolation = "vertex")
    }
    def Mesh "WhiteFloor" (prepend apiSchemas = ["MaterialBindingAPI"]) {
        uniform token subdivisionScheme = "none"
        rel material:binding = </World/Looks/Mat_WhiteFloor>
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1.5, -0.5, 1.0), (1.5, -0.5, 1.0), (1.5, -0.5, -1.0), (-1.5, -0.5, -1.0)]
        normal3f[] normals = [(0, 1, 0), (0, 1, 0), (0, 1, 0), (0, 1, 0)] (interpolation = "vertex")
    }
    def DistantLight "TopSun" {
        float inputs:intensity = 8.0
        bool inputs:normalize = true
        color3f inputs:color = (1.0, 1.0, 1.0)
        float3 xformOp:rotateXYZ = (-90, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }
}
)usda";
        }

        HeadlessHarness h;
        INIT_HARNESS_OR_SKIP(h, /*forceDisableRT=*/false, 320u, 180u);
        h.renderer.setUpscalerConfig({usd_vk::UpscalerBackend::None, 1.0f, 0.25f, false});

        auto samplePatchChannelMean = [](const std::vector<float>& hdr, uint32_t w, uint32_t hgt, float x0Frac,
                                         float x1Frac, float y0Frac, float y1Frac, uint32_t chan) -> float {
            const uint32_t x0 = static_cast<uint32_t>(static_cast<float>(w) * x0Frac);
            const uint32_t x1 = static_cast<uint32_t>(static_cast<float>(w) * x1Frac);
            const uint32_t y0 = static_cast<uint32_t>(static_cast<float>(hgt) * y0Frac);
            const uint32_t y1 = static_cast<uint32_t>(static_cast<float>(hgt) * y1Frac);
            double sum = 0.0;
            size_t count = 0u;
            for (uint32_t y = y0; y < y1; ++y) {
                for (uint32_t x = x0; x < x1; ++x) {
                    const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
                    const float val =
                        (chan < 3u) ? hdr[idx + chan]
                                    : (0.2126f * hdr[idx + 0u] + 0.7152f * hdr[idx + 1u] + 0.0722f * hdr[idx + 2u]);
                    REQUIRE(std::isfinite(val));
                    sum += static_cast<double>(val);
                    ++count;
                }
            }
            REQUIRE(count > 100u);
            return static_cast<float>(sum / static_cast<double>(count));
        };

        // 4a. Primary G-Buffer + Lumen refraction check
        {
            Scene primaryScene;
            REQUIRE(primaryScene.load(primarySplitFile.string()));
            const usd_vk::MeshData* quadMesh = primaryScene.findMeshByPath("/World/SplitQuad");
            REQUIRE(quadMesh != nullptr);
            REQUIRE(quadMesh->materialIndex >= 0);
            const usd_vk::UsdMaterialData& splitMat =
                primaryScene.getMaterials()[static_cast<size_t>(quadMesh->materialIndex)];
            REQUIRE(splitMat.isDielectricGlass);
            REQUIRE_FALSE(splitMat.metallicTexture.empty());

            h.renderer.setScene(&primaryScene);
            h.camera.setFromPose(glm::vec3(0.0f, 0.0f, 2.0f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
            h.activeFovY = 45.0f;
            h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);

            // G-Buffer RoughnessMetallic: left half metallic=0.0 (encoded as glass), right half metallic=1.0
            h.renderer.setDebugView(usd_vk::DebugView::RoughnessMetallic);
            h.renderer.resetTemporalHistory();
            h.renderFrames(4, 0.0f);
            uint32_t rw = 0u, rh = 0u;
            std::vector<float> rmHdr;
            REQUIRE(h.renderer.captureLinearHDR(h.context, rw, rh, rmHdr));
            const float leftMetal = samplePatchChannelMean(rmHdr, rw, rh, 0.30f, 0.42f, 0.35f, 0.65f, 1u);
            const float rightMetal = samplePatchChannelMean(rmHdr, rw, rh, 0.58f, 0.70f, 0.35f, 0.65f, 1u);
            REQUIRE(leftMetal < 0.05f);
            REQUIRE(rightMetal > 0.90f);

            // Final pass: dielectric left half refracts bright green backdrop; metallic right half blocks it!
            h.renderer.setDebugView(usd_vk::DebugView::Final);
            h.renderer.resetTemporalHistory();
            h.renderFrames(12, 0.0f);
            uint32_t fw = 0u, fh = 0u;
            std::vector<float> finHdr;
            REQUIRE(h.renderer.captureLinearHDR(h.context, fw, fh, finHdr));
            const float leftGreen = samplePatchChannelMean(finHdr, fw, fh, 0.30f, 0.42f, 0.35f, 0.65f, 1u);
            const float rightGreen = samplePatchChannelMean(finHdr, fw, fh, 0.58f, 0.70f, 0.35f, 0.65f, 1u);
            SPDLOG_INFO("Test 36 [B1] Primary Split-Metal Glass (RT={}): leftMetal={:.3f} rightMetal={:.3f} "
                        "leftGreen={:.3f} rightGreen={:.3f}",
                        h.renderer.isRayTracingActive() ? "ON" : "OFF", leftMetal, rightMetal, leftGreen, rightGreen);
            if (h.renderer.isRayTracingActive()) {
                REQUIRE(leftGreen > 1.0f);
                REQUIRE(rightGreen < 0.25f);
                REQUIRE(leftGreen > rightGreen * 4.0f);
            } else {
                REQUIRE(rightGreen < 0.25f);
            }
        }

        // 4b. RT evaluateCandidateSurface shadow transmittance check
        {
            Scene shadowScene;
            REQUIRE(shadowScene.load(shadowSplitFile.string()));
            h.renderer.setScene(&shadowScene);
            h.camera.setFromPose(glm::vec3(0.0f, 0.35f, 2.2f), glm::vec3(0.0f, -0.45f, 0.0f),
                                 glm::vec3(0.0f, 1.0f, 0.0f));
            h.activeFovY = 45.0f;
            h.renderer.setCameraLens(h.activeFovY, 0.05f, 50.0f);
            h.renderer.setDebugView(usd_vk::DebugView::Final);
            h.renderer.resetTemporalHistory();
            h.renderFrames(12, 0.0f);

            uint32_t sw = 0u, sh = 0u;
            std::vector<float> shHdr;
            REQUIRE(h.renderer.captureLinearHDR(h.context, sw, sh, shHdr));
            const float floorLeftLum = samplePatchChannelMean(shHdr, sw, sh, 0.30f, 0.42f, 0.45f, 0.65f, 3u);
            const float floorRightLum = samplePatchChannelMean(shHdr, sw, sh, 0.58f, 0.70f, 0.45f, 0.65f, 3u);
            SPDLOG_INFO("Test 36 [B1] RT Shadow Split-Metal Glass (RT={}): floorLeftLum={:.3f} floorRightLum={:.3f}",
                        h.renderer.isRayTracingActive() ? "ON" : "OFF", floorLeftLum, floorRightLum);
            if (h.renderer.isRayTracingActive()) {
                REQUIRE(floorLeftLum > 0.60f);
                REQUIRE(floorRightLum < 0.25f);
                REQUIRE(floorLeftLum > floorRightLum * 3.0f);
            } else {
                REQUIRE(floorLeftLum > 0.60f);
                REQUIRE(floorRightLum > 0.60f);
            }
        }
        REQUIRE(h.context.getValidationErrorCount() == 0u);
    }
}
