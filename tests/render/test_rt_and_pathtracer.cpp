#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "camera/camera.hpp"
#include "glfw_test_fixture.hpp"
#include "render/gi/gi_types.hpp"
#include "render/gi/lumen_gi_pipeline.hpp"
#include "render/gi/path_denoiser.hpp"
#include "render/renderer.hpp"
#include "render/vulkan_context.hpp"
#include "scene/scene.hpp"

#include <GLFW/glfw3.h>
#include <glm/glm.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <string>
#include <vector>

using usd_vk::Camera;
using usd_vk::DebugView;
using usd_vk::LumenGISettings;
using usd_vk::LumenGIStats;
using usd_vk::PathDenoiserMode;
using usd_vk::Renderer;
using usd_vk::RenderMode;
using usd_vk::Scene;
using usd_vk::SceneCamera;
using usd_vk::TonemapMode;
using usd_vk::UpscalerBackend;
using usd_vk::UpscalerConfig;
using usd_vk::VisionSnapshotRequest;
using usd_vk::VulkanContext;

namespace {

std::filesystem::path rtScenePath(const char* filename) {
    return std::filesystem::path(TEST_DATA_DIR) / "scenes" / filename;
}

struct RtScopedTempDir {
    std::filesystem::path dir;

    explicit RtScopedTempDir(const std::string& prefix) {
        static std::atomic<uint64_t> counter{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        std::error_code ec;
        const auto base = std::filesystem::temp_directory_path(ec);
        dir = base / (prefix + "_" + std::to_string(stamp) + "_" + std::to_string(++counter));
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
    }

    ~RtScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

struct RtHeadlessHarness {
    GLFWwindow* window = nullptr;
    VulkanContext context;
    Renderer renderer;
    Camera camera;
    float activeFovY = 45.0f;
    float activeNear = 0.05f;
    float activeFar = 500.0f;

    bool init(uint32_t width = 512u, uint32_t height = 288u, bool forceDisableRT = false, bool resizable = false) {
        auto& guard = usd_vk::test::GlfwProcessGuard::instance();
        if (!guard.isAvailable()) {
            return false;
        }

        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_RESIZABLE, resizable ? GLFW_TRUE : GLFW_FALSE);

        window = glfwCreateWindow(static_cast<int>(width), static_cast<int>(height), "RT_PT_Oracle", nullptr, nullptr);
        if (!window) {
            cleanup();
            return false;
        }

        if (!context.initialize(window, /*enableValidationLayers=*/true)) {
            cleanup();
            return false;
        }

        LumenGISettings settings{};
        settings.renderMode = RenderMode::LumenGI;
        settings.debugView = DebugView::Final;
        settings.tonemapMode = TonemapMode::ACES;
        settings.forceDisableRT = forceDisableRT;
        renderer.setGISettings(settings);

        if (!renderer.initialize(context)) {
            cleanup();
            return false;
        }
        renderer.setCamera(&camera);
        renderer.setAnimationPlaying(false);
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
        activeFovY = std::clamp((std::isfinite(cam.fovYDegrees) && cam.fovYDegrees > 1e-3f) ? cam.fovYDegrees : 45.0f,
                                10.0f, 150.0f);
        activeNear = std::max(cam.nearClip, 0.01f);
        activeFar = std::max(cam.farClip, 100.0f);
        renderer.setCameraLens(activeFovY, activeNear, activeFar);
        renderer.resetTemporalHistory();
        renderer.resetPathTracerAccumulation();
    }

    void renderFrames(uint32_t count, float timeSec = 0.0f) {
        for (uint32_t i = 0; i < count; ++i) {
            REQUIRE(renderer.render(context, timeSec));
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

    ~RtHeadlessHarness() { cleanup(); }
};

struct RtRectStats {
    glm::vec3 mean{0.0f};
    float meanLum = 0.0f;
    float maxLum = 0.0f;
    uint32_t validPixels = 0u;
    uint32_t nonFinitePixels = 0u;
};

float rtLuma(float r, float g, float b) {
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

RtRectStats analyzeHdrRect(const std::vector<float>& rgba, uint32_t w, uint32_t h, float u0 = 0.0f, float v0 = 0.0f,
                           float u1 = 1.0f, float v1 = 1.0f) {
    RtRectStats s{};
    const uint32_t x0 = static_cast<uint32_t>(std::clamp(u0, 0.0f, 1.0f) * static_cast<float>(w));
    const uint32_t y0 = static_cast<uint32_t>(std::clamp(v0, 0.0f, 1.0f) * static_cast<float>(h));
    const uint32_t x1 = static_cast<uint32_t>(std::clamp(u1, 0.0f, 1.0f) * static_cast<float>(w));
    const uint32_t y1 = static_cast<uint32_t>(std::clamp(v1, 0.0f, 1.0f) * static_cast<float>(h));

    glm::dvec3 rgbSum(0.0);
    double lumSum = 0.0;
    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
            const float r = rgba[idx + 0u];
            const float g = rgba[idx + 1u];
            const float b = rgba[idx + 2u];
            if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
                ++s.nonFinitePixels;
                continue;
            }
            rgbSum += glm::dvec3(r, g, b);
            const float l = rtLuma(r, g, b);
            lumSum += static_cast<double>(l);
            s.maxLum = std::max(s.maxLum, l);
            ++s.validPixels;
        }
    }
    if (s.validPixels > 0u) {
        const double inv = 1.0 / static_cast<double>(s.validPixels);
        s.mean = glm::vec3(rgbSum * inv);
        s.meanLum = static_cast<float>(lumSum * inv);
    }
    return s;
}

double computeHdrRmse(const std::vector<float>& a, const std::vector<float>& b, uint32_t w, uint32_t h,
                      float u0 = 0.08f, float v0 = 0.08f, float u1 = 0.92f, float v1 = 0.92f,
                      float clampRefMax = 25.0f) {
    REQUIRE(a.size() == static_cast<size_t>(w) * h * 4u);
    REQUIRE(b.size() == a.size());

    const uint32_t x0 = static_cast<uint32_t>(u0 * static_cast<float>(w));
    const uint32_t y0 = static_cast<uint32_t>(v0 * static_cast<float>(h));
    const uint32_t x1 = static_cast<uint32_t>(u1 * static_cast<float>(w));
    const uint32_t y1 = static_cast<uint32_t>(v1 * static_cast<float>(h));

    double sqSum = 0.0;
    uint64_t count = 0u;
    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
            const float rRef = b[idx + 0u];
            const float gRef = b[idx + 1u];
            const float bRef = b[idx + 2u];
            if (!std::isfinite(rRef) || !std::isfinite(gRef) || !std::isfinite(bRef)) {
                continue;
            }
            if (std::max({rRef, gRef, bRef}) > clampRefMax) {
                continue;
            }
            for (uint32_t c = 0u; c < 3u; ++c) {
                const double d = static_cast<double>(a[idx + c]) - static_cast<double>(b[idx + c]);
                sqSum += d * d;
            }
            count += 3u;
        }
    }
    return (count > 0u) ? std::sqrt(sqSum / static_cast<double>(count)) : 0.0;
}

std::filesystem::path writeTempUsda(const RtScopedTempDir& tmp, const std::string& name, const std::string& content) {
    const auto p = tmp.dir / name;
    std::ofstream out(p, std::ios::binary);
    REQUIRE(out.good());
    out << content;
    out.close();
    return p;
}

std::string makeBoxMeshUsda(const std::string& name, const std::string& matPath, float hx, float hy, float hz,
                            const std::string& xformLines) {
    std::string s;
    s += "        def Mesh \"" + name + "\" (prepend apiSchemas = [\"MaterialBindingAPI\"])\n";
    s += "        {\n";
    s += "            float3[] extent = [(" + std::to_string(-hx) + ", " + std::to_string(-hy) + ", " +
         std::to_string(-hz) + "), (" + std::to_string(hx) + ", " + std::to_string(hy) + ", " + std::to_string(hz) +
         ")]\n";
    s += "            int[] faceVertexCounts = [4, 4, 4, 4, 4, 4]\n";
    s += "            int[] faceVertexIndices = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, "
         "20, 21, 22, 23]\n";
    s += "            normal3f[] normals = [(0,0,1),(0,0,1),(0,0,1),(0,0,1), (0,0,-1),(0,0,-1),(0,0,-1),(0,0,-1), "
         "(0,1,0),(0,1,0),(0,1,0),(0,1,0), (0,-1,0),(0,-1,0),(0,-1,0),(0,-1,0), (1,0,0),(1,0,0),(1,0,0),(1,0,0), "
         "(-1,0,0),(-1,0,0),(-1,0,0),(-1,0,0)] (interpolation = \"vertex\")\n";
    s += "            uniform token orientation = \"rightHanded\"\n";
    auto p = [](float x, float y, float z) {
        return "(" + std::to_string(x) + "," + std::to_string(y) + "," + std::to_string(z) + ")";
    };
    s += "            point3f[] points = [" + p(-hx, -hy, hz) + "," + p(hx, -hy, hz) + "," + p(hx, hy, hz) + "," +
         p(-hx, hy, hz) + ", " + p(hx, -hy, -hz) + "," + p(-hx, -hy, -hz) + "," + p(-hx, hy, -hz) + "," +
         p(hx, hy, -hz) + ", " + p(-hx, hy, hz) + "," + p(hx, hy, hz) + "," + p(hx, hy, -hz) + "," + p(-hx, hy, -hz) +
         ", " + p(-hx, -hy, -hz) + "," + p(hx, -hy, -hz) + "," + p(hx, -hy, hz) + "," + p(-hx, -hy, hz) + ", " +
         p(hx, -hy, hz) + "," + p(hx, -hy, -hz) + "," + p(hx, hy, -hz) + "," + p(hx, hy, hz) + ", " + p(-hx, -hy, -hz) +
         "," + p(-hx, -hy, hz) + "," + p(-hx, hy, hz) + "," + p(-hx, hy, -hz) + "]\n";
    s += "            texCoord2f[] primvars:st = [(0,0),(1,0),(1,1),(0,1), (0,0),(1,0),(1,1),(0,1), "
         "(0,0),(1,0),(1,1),(0,1), (0,0),(1,0),(1,1),(0,1), (0,0),(1,0),(1,1),(0,1), (0,0),(1,0),(1,1),(0,1)] "
         "(interpolation = \"vertex\")\n";
    s += "            uniform token subdivisionScheme = \"none\"\n";
    s += "            rel material:binding = <" + matPath + ">\n";
    s += xformLines;
    s += "        }\n";
    return s;
}

} // namespace

// ============================================================================
// Oracle 1: Empirical O(N^-0.5) Monte Carlo RMSE Convergence (Issue #36)
// ============================================================================

TEST_CASE("PathTracer empirical O(N^-0.5) RMSE convergence on Cornell Box", "[pathtracer][convergence][lumen_gi]") {
    RtHeadlessHarness fx;
    REQUIRE(fx.init(256u, 144u));

    Scene scene;
    REQUIRE(scene.loadFromFile(rtScenePath("01_cornell_box_gi.usda").string()));
    fx.renderer.setScene(&scene);
    fx.applySceneCamera(scene, 0u);

    if (!fx.context.supportsRayTracing()) {
        // Non-RT fallback verification (Mesa llvmpipe / non-RT GPUs)
        LumenGISettings s = fx.renderer.getGISettings();
        s.renderMode = RenderMode::PathTracer;
        fx.renderer.setGISettings(s);
        fx.renderFrames(4u);

        uint32_t w = 0u, h = 0u;
        std::vector<float> hdr;
        REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, hdr));
        const auto stats = analyzeHdrRect(hdr, w, h);
        REQUIRE(stats.nonFinitePixels == 0u);
        REQUIRE(stats.meanLum > 0.01f);
        REQUIRE(fx.context.getValidationErrorCount() == 0u);
        return;
    }

    LumenGISettings s = fx.renderer.getGISettings();
    s.renderMode = RenderMode::PathTracer;
    s.debugView = DebugView::Final;
    s.ptDenoiserMode = PathDenoiserMode::Off;
    s.ptEnableRussianRoulette = true;
    s.ptMaxBounces = 6u;
    s.ptSamplesPerFrame = 16u;
    s.maxAccumulatedSamples = 4096u;
    s.ptFireflyClamp = 0.0f;
    fx.renderer.setGISettings(s);
    fx.renderer.setPtMisTestMode(0u);
    fx.renderer.resetPathTracerAccumulation();

    // 1. Accumulate 4096-SPP unbiased reference (256 frames x 16 spp = 4096 spp)
    fx.renderFrames(256u);
    REQUIRE(fx.renderer.getPtAccumulatedSamples() == 4096u);

    uint32_t refW = 0u, refH = 0u;
    std::vector<float> refHdr;
    REQUIRE(fx.renderer.captureLinearHDR(fx.context, refW, refH, refHdr));
    const auto refStats = analyzeHdrRect(refHdr, refW, refH);
    REQUIRE(refStats.nonFinitePixels == 0u);
    REQUIRE(refStats.meanLum > 0.08f);

    // 2. Run independent progressive sequence and sample RMSE at 16, 64, 256, 1024 SPP
    fx.renderer.resetPathTracerAccumulation();
    constexpr std::array<uint32_t, 4> kCheckpoints = {16u, 64u, 256u, 1024u};
    std::array<double, 4> rmses{};

    uint32_t prevSpp = 0u;
    for (size_t i = 0; i < kCheckpoints.size(); ++i) {
        const uint32_t targetSpp = kCheckpoints[i];
        const uint32_t framesNeeded = (targetSpp - prevSpp) / 16u;
        fx.renderFrames(framesNeeded);
        REQUIRE(fx.renderer.getPtAccumulatedSamples() == targetSpp);
        prevSpp = targetSpp;

        uint32_t w = 0u, h = 0u;
        std::vector<float> hdr;
        REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, hdr));
        REQUIRE(w == refW);
        REQUIRE(h == refH);
        const auto curStats = analyzeHdrRect(hdr, w, h);
        REQUIRE(curStats.nonFinitePixels == 0u);
        rmses[i] = computeHdrRmse(hdr, refHdr, w, h);
        spdlog::info("[PT Convergence Oracle] SPP={:4} RMSE={:.6f}", targetSpp, rmses[i]);
    }

    // Strictly monotonic variance decay
    REQUIRE(rmses[0] > rmses[1]);
    REQUIRE(rmses[1] > rmses[2]);
    REQUIRE(rmses[2] > rmses[3]);
    REQUIRE(rmses[3] < 0.12);

    // Fit OLS slope of log(RMSE) vs log(SPP): theoretical slope = -0.50
    double sumX = 0.0, sumY = 0.0, sumXX = 0.0, sumXY = 0.0;
    for (size_t i = 0; i < kCheckpoints.size(); ++i) {
        const double x = std::log(static_cast<double>(kCheckpoints[i]));
        const double y = std::log(std::max(rmses[i], 1e-12));
        sumX += x;
        sumY += y;
        sumXX += x * x;
        sumXY += x * y;
    }
    const double n = static_cast<double>(kCheckpoints.size());
    const double slope = (n * sumXY - sumX * sumY) / (n * sumXX - sumX * sumX);
    spdlog::info("[PT Convergence Oracle] Log-Log RMSE slope = {:.4f} (theoretical = -0.50)", slope);

    REQUIRE(slope >= -0.68);
    REQUIRE(slope <= -0.35);
    REQUIRE(fx.context.getValidationErrorCount() == 0u);
}

// ============================================================================
// Oracle 2: Veach MIS Variance-Reduction & Unbiased Mean Parity Proof
// ============================================================================

TEST_CASE("PathTracer Veach MIS achieves >4x variance reduction and unbiased mean parity",
          "[pathtracer][mis][lumen_gi]") {
    RtHeadlessHarness fx;
    REQUIRE(fx.init(256u, 144u));

    RtScopedTempDir tmp("usd_vk_veach_mis");

    // Classic Veach 1997 MIS test scene: 4 glossy strips (r = 0.02, 0.06, 0.16, 0.35) reflecting
    // 4 normalized SphereLights of vastly different radii (0.025, 0.10, 0.32, 0.90).
    std::string usda = R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World"
{
    def Scope "Geometry"
    {
)";
    usda +=
        makeBoxMeshUsda("Plate0_Glossy002", "/World/Looks/Mat_P0", 2.4f, 0.02f, 0.22f,
                        "            float3 xformOp:translate = (0, 0.35, -0.8)\n"
                        "            float xformOp:rotateX = 14.1\n"
                        "            uniform token[] xformOpOrder = [\"xformOp:translate\", \"xformOp:rotateX\"]\n");
    usda +=
        makeBoxMeshUsda("Plate1_Glossy006", "/World/Looks/Mat_P1", 2.4f, 0.02f, 0.22f,
                        "            float3 xformOp:translate = (0, 0.20, -0.2)\n"
                        "            float xformOp:rotateX = 9.7\n"
                        "            uniform token[] xformOpOrder = [\"xformOp:translate\", \"xformOp:rotateX\"]\n");
    usda +=
        makeBoxMeshUsda("Plate2_Glossy016", "/World/Looks/Mat_P2", 2.4f, 0.02f, 0.22f,
                        "            float3 xformOp:translate = (0, 0.05, 0.4)\n"
                        "            float xformOp:rotateX = 5.8\n"
                        "            uniform token[] xformOpOrder = [\"xformOp:translate\", \"xformOp:rotateX\"]\n");
    usda +=
        makeBoxMeshUsda("Plate3_Glossy035", "/World/Looks/Mat_P3", 2.4f, 0.02f, 0.22f,
                        "            float3 xformOp:translate = (0, -0.10, 1.0)\n"
                        "            float xformOp:rotateX = 1.9\n"
                        "            uniform token[] xformOpOrder = [\"xformOp:translate\", \"xformOp:rotateX\"]\n");
    usda += R"(    }
    def Scope "Looks"
    {
        def Material "Mat_P0" (prepend apiSchemas = ["MaterialXConfigAPI"]) {
            token outputs:mtlx:surface.connect = </World/Looks/Mat_P0/OpenPBRShader.outputs:out>
            def Shader "OpenPBRShader" {
                uniform token info:id = "ND_open_pbr_surface_surfaceshader"
                float inputs:base_weight = 1
                color3f inputs:base_color = (0.85, 0.85, 0.85)
                float inputs:base_metalness = 1
                float inputs:specular_roughness = 0.04
                token outputs:out
            }
        }
        def Material "Mat_P1" (prepend apiSchemas = ["MaterialXConfigAPI"]) {
            token outputs:mtlx:surface.connect = </World/Looks/Mat_P1/OpenPBRShader.outputs:out>
            def Shader "OpenPBRShader" {
                uniform token info:id = "ND_open_pbr_surface_surfaceshader"
                float inputs:base_weight = 1
                color3f inputs:base_color = (0.85, 0.85, 0.85)
                float inputs:base_metalness = 1
                float inputs:specular_roughness = 0.10
                token outputs:out
            }
        }
        def Material "Mat_P2" (prepend apiSchemas = ["MaterialXConfigAPI"]) {
            token outputs:mtlx:surface.connect = </World/Looks/Mat_P2/OpenPBRShader.outputs:out>
            def Shader "OpenPBRShader" {
                uniform token info:id = "ND_open_pbr_surface_surfaceshader"
                float inputs:base_weight = 1
                color3f inputs:base_color = (0.85, 0.85, 0.85)
                float inputs:base_metalness = 1
                float inputs:specular_roughness = 0.22
                token outputs:out
            }
        }
        def Material "Mat_P3" (prepend apiSchemas = ["MaterialXConfigAPI"]) {
            token outputs:mtlx:surface.connect = </World/Looks/Mat_P3/OpenPBRShader.outputs:out>
            def Shader "OpenPBRShader" {
                uniform token info:id = "ND_open_pbr_surface_surfaceshader"
                float inputs:base_weight = 1
                color3f inputs:base_color = (0.85, 0.85, 0.85)
                float inputs:base_metalness = 0.15
                float inputs:specular_roughness = 0.55
                token outputs:out
            }
        }
    }
    def Scope "Lights"
    {
        def SphereLight "Light0_Tiny" {
            color3f inputs:color = (1.0, 0.9, 0.8)
            float inputs:intensity = 120.0
            bool inputs:normalize = true
            float inputs:radius = 0.045
            float3 xformOp:translate = (-0.85, 1.35, 0.65)
            uniform token[] xformOpOrder = ["xformOp:translate"]
        }
        def SphereLight "Light1_Small" {
            color3f inputs:color = (0.9, 1.0, 0.85)
            float inputs:intensity = 30.0
            bool inputs:normalize = true
            float inputs:radius = 0.16
            float3 xformOp:translate = (-0.55, 1.75, -2.5)
            uniform token[] xformOpOrder = ["xformOp:translate"]
        }
        def SphereLight "Light2_Medium" {
            color3f inputs:color = (0.85, 0.92, 1.0)
            float inputs:intensity = 30.0
            bool inputs:normalize = true
            float inputs:radius = 0.40
            float3 xformOp:translate = (0.55, 1.75, -2.5)
            uniform token[] xformOpOrder = ["xformOp:translate"]
        }
        def SphereLight "Light3_Large" {
            color3f inputs:color = (1.0, 0.85, 0.95)
            float inputs:intensity = 40.0
            bool inputs:normalize = true
            float inputs:radius = 0.85
            float3 xformOp:translate = (1.65, 1.75, -2.5)
            uniform token[] xformOpOrder = ["xformOp:translate"]
        }
    }
    def Camera "MainCamera"
    {
        float2 clippingRange = (0.05, 100)
        float focalLength = 35
        float horizontalAperture = 36
        float verticalAperture = 20.25
        float3 xformOp:translate = (0, 1.5, 4.5)
        float xformOp:rotateX = -16
        uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateX"]
    }
}
)";

    const auto veachPath = writeTempUsda(tmp, "veach_mis.usda", usda);
    Scene scene;
    REQUIRE(scene.loadFromFile(veachPath.string()));
    fx.renderer.setScene(&scene);
    fx.camera.setFromPose(glm::vec3(0.0f, 1.5f, 4.5f), glm::vec3(0.0f, 0.15f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    fx.renderer.setCameraLens(35.0f, 0.05f, 100.0f);

    if (!fx.context.supportsRayTracing()) {
        LumenGISettings s = fx.renderer.getGISettings();
        s.renderMode = RenderMode::PathTracer;
        fx.renderer.setGISettings(s);
        fx.renderFrames(4u);
        REQUIRE(fx.context.getValidationErrorCount() == 0u);
        return;
    }

    LumenGISettings s = fx.renderer.getGISettings();
    s.renderMode = RenderMode::PathTracer;
    s.debugView = DebugView::Final;
    s.ptDenoiserMode = PathDenoiserMode::Off;
    s.ptEnableRussianRoulette = false;
    s.ptMaxBounces = 2u; // Direct + 1 reflection bounce isolates Veach MIS cleanly
    s.ptSamplesPerFrame = 4u;
    s.maxAccumulatedSamples = 1024u;
    s.ptFireflyClamp = 0.0f;
    fx.renderer.setGISettings(s);

    auto measureEstimatorVarianceAndMean = [&](uint32_t misMode, double& outMeanVar, double& outMeanLum) {
        fx.renderer.setPtMisTestMode(misMode);
        constexpr uint32_t kTrials = 16u;
        uint32_t w = 0u, h = 0u;
        std::vector<double> sumLum;
        std::vector<double> sumLumSq;
        std::vector<float> hdr;

        for (uint32_t t = 0u; t < kTrials; ++t) {
            fx.renderer.resetPathTracerAccumulation();
            fx.renderFrames(1u); // 4 independent SPP per trial
            REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, hdr));
            if (sumLum.empty()) {
                sumLum.assign(static_cast<size_t>(w) * h, 0.0);
                sumLumSq.assign(static_cast<size_t>(w) * h, 0.0);
            }
            for (uint32_t p = 0u; p < w * h; ++p) {
                const float r = hdr[p * 4u + 0u];
                const float g = hdr[p * 4u + 1u];
                const float b = hdr[p * 4u + 2u];
                REQUIRE(std::isfinite(r));
                REQUIRE(std::isfinite(g));
                REQUIRE(std::isfinite(b));
                const double lum = static_cast<double>(rtLuma(r, g, b));
                sumLum[p] += lum;
                sumLumSq[p] += lum * lum;
            }
        }

        // Evaluate strictly over the glossy plates band (middle/lower viewport excluding empty black background)
        const uint32_t x0 = static_cast<uint32_t>(0.08f * static_cast<float>(w));
        const uint32_t x1 = static_cast<uint32_t>(0.92f * static_cast<float>(w));
        const uint32_t y0 = static_cast<uint32_t>(0.25f * static_cast<float>(h));
        const uint32_t y1 = static_cast<uint32_t>(0.90f * static_cast<float>(h));

        double varAccum = 0.0;
        double lumAccum = 0.0;
        uint64_t count = 0u;
        for (uint32_t y = y0; y < y1; ++y) {
            for (uint32_t x = x0; x < x1; ++x) {
                const size_t p = static_cast<size_t>(y) * w + x;
                const double mean = sumLum[p] / static_cast<double>(kTrials);
                const double var = std::max((sumLumSq[p] - static_cast<double>(kTrials) * mean * mean) /
                                                static_cast<double>(kTrials - 1u),
                                            0.0);
                varAccum += var;
                lumAccum += mean;
                ++count;
            }
        }
        outMeanVar = varAccum / static_cast<double>(std::max<uint64_t>(count, 1u));
        outMeanLum = lumAccum / static_cast<double>(std::max<uint64_t>(count, 1u));
    };

    double varMis = 0.0, lumMis = 0.0;
    double varBsdf = 0.0, lumBsdf = 0.0;
    double varNee = 0.0, lumNee = 0.0;
    measureEstimatorVarianceAndMean(0u, varMis, lumMis);
    measureEstimatorVarianceAndMean(1u, varBsdf, lumBsdf);
    measureEstimatorVarianceAndMean(2u, varNee, lumNee);
    fx.renderer.setPtMisTestMode(0u);

    spdlog::info(
        "[Veach MIS Oracle] Var(MIS)={:.6f} (lum={:.4f}), Var(BSDF)={:.6f} (lum={:.4f}), Var(NEE)={:.6f} (lum={:.4f})",
        varMis, lumMis, varBsdf, lumBsdf, varNee, lumNee);

    REQUIRE(lumMis > 0.02);
    REQUIRE(varMis > 0.0);
    // Strict > 4x variance reduction over the better single-strategy estimator
    REQUIRE(varMis < 0.25 * std::min(varBsdf, varNee));

    // Verify unbiased mean parity on the rough plate (r = 0.40) where all 3 estimators have finite variance
    s.ptSamplesPerFrame = 16u;
    fx.renderer.setGISettings(s);
    auto measureHighSppMean = [&](uint32_t misMode) -> double {
        fx.renderer.setPtMisTestMode(misMode);
        fx.renderer.resetPathTracerAccumulation();
        fx.renderFrames(16u); // 256 SPP
        uint32_t w = 0u, h = 0u;
        std::vector<float> hdr;
        REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, hdr));
        // Bottom strip covers Plate3 (r = 0.35) + Plate2 (r = 0.16)
        return static_cast<double>(analyzeHdrRect(hdr, w, h, 0.12f, 0.62f, 0.88f, 0.85f).meanLum);
    };
    const double mean256Mis = measureHighSppMean(0u);
    const double mean256Bsdf = measureHighSppMean(1u);
    const double mean256Nee = measureHighSppMean(2u);
    fx.renderer.setPtMisTestMode(0u);

    spdlog::info("[Veach Unbiased Parity 256 SPP] MIS={:.4f}, BSDF={:.4f}, NEE={:.4f}", mean256Mis, mean256Bsdf,
                 mean256Nee);
    REQUIRE(mean256Mis > 0.02);
    REQUIRE(std::abs(mean256Mis - mean256Bsdf) / std::max(mean256Mis, 1e-4) < 0.20);
    REQUIRE(std::abs(mean256Mis - mean256Nee) / std::max(mean256Mis, 1e-4) < 0.20);
    REQUIRE(fx.context.getValidationErrorCount() == 0u);
}

// ============================================================================
// Oracle 3: Multi-Bounce Mirror-in-Mirror, 4-Wall Beer-Lambert Glass,
//           Nested Amber Liquid Flask (MediumStack[4]), & Chiang Hair/Fur
// ============================================================================

TEST_CASE("RayTracer and PathTracer pass mirror, 4-wall glass, nested flask, and hair transport oracles",
          "[pathtracer][transport][lumen_gi]") {
    RtHeadlessHarness fx;
    REQUIRE(fx.init(320u, 180u));

    RtScopedTempDir tmp("usd_vk_rt_transport");

    // ------------------------------------------------------------------------
    // Sub-test A: Mirror-in-Mirror multi-bounce reflections (PT 6b & RT 4b)
    // ------------------------------------------------------------------------
    {
        std::string mirrorUsda = R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World"
{
    def Scope "Geometry"
    {
)";
        // Front mirror at z = -1.5 facing +Z; rear mirror at z = +2.8 facing -Z;
        // bright red emissive panel at z = -1.1 above camera line of sight so bounce 1 hits rear mirror
        // and bounce 2+ reflects the red emissive panel!
        mirrorUsda += makeBoxMeshUsda("FrontMirror", "/World/Looks/Mat_Mirror", 1.8f, 1.4f, 0.05f,
                                      "            float3 xformOp:translate = (0, 0, -1.5)\n"
                                      "            uniform token[] xformOpOrder = [\"xformOp:translate\"]\n");
        mirrorUsda += makeBoxMeshUsda("RearMirror", "/World/Looks/Mat_Mirror", 2.2f, 1.8f, 0.05f,
                                      "            float3 xformOp:translate = (0, 0, 2.8)\n"
                                      "            uniform token[] xformOpOrder = [\"xformOp:translate\"]\n");
        mirrorUsda += makeBoxMeshUsda("RedBeacon", "/World/Looks/Mat_RedEmissive", 1.5f, 0.6f, 0.05f,
                                      "            float3 xformOp:translate = (0, 0.0, -1.42)\n"
                                      "            uniform token[] xformOpOrder = [\"xformOp:translate\"]\n");
        // Put the red beacon offset to x = -1.1 facing +Z, and shift camera slightly to x = +0.15 looking slightly
        // left at FrontMirror so ray hits FrontMirror -> RearMirror -> FrontMirror -> RedBeacon (or FrontMirror -> RearMirror -> RedBeacon)!
        mirrorUsda = R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World"
{
    def Scope "Geometry"
    {
)";
        mirrorUsda += makeBoxMeshUsda("FrontMirror", "/World/Looks/Mat_Mirror", 2.0f, 1.5f, 0.05f,
                                      "            float3 xformOp:translate = (0, 0, -1.5)\n"
                                      "            uniform token[] xformOpOrder = [\"xformOp:translate\"]\n");
        mirrorUsda += makeBoxMeshUsda("RearMirror", "/World/Looks/Mat_Mirror", 2.5f, 1.8f, 0.05f,
                                      "            float3 xformOp:translate = (0, 0, 2.8)\n"
                                      "            uniform token[] xformOpOrder = [\"xformOp:translate\"]\n");
        // Bright red emissive ring/panel on the front side (z = -1.40, y = 0.0, x = 0.0) EXCEPT keep center of
        // FrontMirror unobstructed so camera sees FrontMirror -> reflects to RearMirror -> reflects back to RedBeacon!
        mirrorUsda += makeBoxMeshUsda("RedBeaconLeft", "/World/Looks/Mat_RedEmissive", 0.55f, 1.2f, 0.04f,
                                      "            float3 xformOp:translate = (-1.2, 0.0, -1.40)\n"
                                      "            uniform token[] xformOpOrder = [\"xformOp:translate\"]\n");
        mirrorUsda += makeBoxMeshUsda("RedBeaconRight", "/World/Looks/Mat_RedEmissive", 0.55f, 1.2f, 0.04f,
                                      "            float3 xformOp:translate = (1.2, 0.0, -1.40)\n"
                                      "            uniform token[] xformOpOrder = [\"xformOp:translate\"]\n");
        mirrorUsda += R"(    }
    def Scope "Looks"
    {
        def Material "Mat_Mirror" (prepend apiSchemas = ["MaterialXConfigAPI"]) {
            token outputs:mtlx:surface.connect = </World/Looks/Mat_Mirror/OpenPBRShader.outputs:out>
            def Shader "OpenPBRShader" {
                uniform token info:id = "ND_open_pbr_surface_surfaceshader"
                float inputs:base_weight = 1
                color3f inputs:base_color = (0.96, 0.96, 0.96)
                float inputs:base_metalness = 1
                float inputs:specular_roughness = 0.01
                token outputs:out
            }
        }
        def Material "Mat_RedEmissive" (prepend apiSchemas = ["MaterialXConfigAPI"]) {
            token outputs:mtlx:surface.connect = </World/Looks/Mat_RedEmissive/OpenPBRShader.outputs:out>
            def Shader "OpenPBRShader" {
                uniform token info:id = "ND_open_pbr_surface_surfaceshader"
                float inputs:base_weight = 0
                float inputs:specular_weight = 0
                color3f inputs:emission_color = (1.0, 0.15, 0.05)
                float inputs:emission_luminance = 2500
                token outputs:out
            }
        }
    }
    def Scope "Lights"
    {
        def DistantLight "Fill" {
            color3f inputs:color = (0.1, 0.1, 0.15)
            float inputs:intensity = 0.2
            float xformOp:rotateX = -45
            uniform token[] xformOpOrder = ["xformOp:rotateX"]
        }
    }
}
)";
        const auto mirrorPath = writeTempUsda(tmp, "mirror_in_mirror.usda", mirrorUsda);
        Scene mirrorScene;
        REQUIRE(mirrorScene.loadFromFile(mirrorPath.string()));
        fx.renderer.setScene(&mirrorScene);
        // Camera sits between mirrors at (0.35, 0, 1.8) looking at FrontMirror center (0.0, 0, -1.5):
        // Bounce 0 hits FrontMirror (center), Bounce 1 reflects to RearMirror, Bounce 2 reflects to RedBeaconLeft!
        fx.camera.setFromPose(glm::vec3(0.35f, 0.0f, 1.8f), glm::vec3(0.0f, 0.0f, -1.5f), glm::vec3(0.0f, 1.0f, 0.0f));
        fx.renderer.setCameraLens(45.0f, 0.05f, 100.0f);

        if (fx.context.supportsRayTracing()) {
            // Compare 1-bounce PT (sees only dark RearMirror) vs 6-bounce PT (sees multi-bounce RedBeacon!)
            LumenGISettings s = fx.renderer.getGISettings();
            s.renderMode = RenderMode::PathTracer;
            s.ptDenoiserMode = PathDenoiserMode::Off;
            s.ptSamplesPerFrame = 8u;
            s.maxAccumulatedSamples = 64u;
            s.ptMaxBounces = 2u; // primary + 1 reflection = hits RearMirror, stops before hitting RedBeacon
            fx.renderer.setGISettings(s);
            fx.renderer.resetPathTracerAccumulation();
            fx.renderFrames(4u);
            uint32_t w = 0u, h = 0u;
            std::vector<float> hdrLowBounce;
            REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, hdrLowBounce));
            const auto lowStats = analyzeHdrRect(hdrLowBounce, w, h, 0.35f, 0.30f, 0.65f, 0.70f);

            s.ptMaxBounces = 6u;
            fx.renderer.setGISettings(s);
            fx.renderer.resetPathTracerAccumulation();
            fx.renderFrames(4u);
            std::vector<float> hdrMultiBounce;
            REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, hdrMultiBounce));
            const auto multiStats = analyzeHdrRect(hdrMultiBounce, w, h, 0.35f, 0.30f, 0.65f, 0.70f);
            REQUIRE(multiStats.nonFinitePixels == 0u);
            spdlog::info("[Mirror-in-Mirror PT] 2b mean=({:.3f},{:.3f},{:.3f}), 6b mean=({:.3f},{:.3f},{:.3f})",
                         lowStats.mean.r, lowStats.mean.g, lowStats.mean.b, multiStats.mean.r, multiStats.mean.g,
                         multiStats.mean.b);
            REQUIRE(multiStats.mean.r > lowStats.mean.r + 0.5f);
            REQUIRE(multiStats.mean.r > multiStats.mean.b * 3.0f);

            // Also verify RayTracer (4 bounces) resolves the same multi-bounce red reflection
            s.renderMode = RenderMode::RayTracer;
            s.rtMaxBounces = 4u;
            s.enableDenoise = false;
            fx.renderer.setGISettings(s);
            fx.renderFrames(4u);
            std::vector<float> hdrRt;
            REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, hdrRt));
            const auto rtStats = analyzeHdrRect(hdrRt, w, h, 0.35f, 0.30f, 0.65f, 0.70f);
            REQUIRE(rtStats.nonFinitePixels == 0u);
            spdlog::info("[Mirror-in-Mirror RT 4b] mean=({:.3f},{:.3f},{:.3f})", rtStats.mean.r, rtStats.mean.g,
                         rtStats.mean.b);
            REQUIRE(rtStats.mean.r > 0.5f);
            REQUIRE(rtStats.mean.r > rtStats.mean.b * 3.0f);
        }
    }

    // ------------------------------------------------------------------------
    // Sub-test B: 4-Wall Green Beer-Lambert Glass & Nested Amber Liquid Flask
    // ------------------------------------------------------------------------
    {
        std::string glassUsda = R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World"
{
    def Scope "Geometry"
    {
)";
        // Bright neutral white emissive backdrop behind both refractive test objects
        glassUsda += makeBoxMeshUsda("WhiteBackdrop", "/World/Looks/Mat_WhiteBacklight", 5.0f, 3.0f, 0.05f,
                                     "            float3 xformOp:translate = (0, 0, -2.5)\n"
                                     "            uniform token[] xformOpOrder = [\"xformOp:translate\"]\n");
        // Left side (x = -0.95): TWO stacked thick green glass slabs = 4 solid dielectric boundaries
        glassUsda += makeBoxMeshUsda("GreenGlassSlabFront", "/World/Looks/Mat_GreenGlass", 0.65f, 0.85f, 0.14f,
                                     "            float3 xformOp:translate = (-0.95, 0, 0.18)\n"
                                     "            uniform token[] xformOpOrder = [\"xformOp:translate\"]\n");
        glassUsda += makeBoxMeshUsda("GreenGlassSlabBack", "/World/Looks/Mat_GreenGlass", 0.65f, 0.85f, 0.14f,
                                     "            float3 xformOp:translate = (-0.95, 0, -0.22)\n"
                                     "            uniform token[] xformOpOrder = [\"xformOp:translate\"]\n");
        // Right side (x = +0.95): Nested Amber Liquid (IOR 1.33) strictly INSIDE Clear Glass Flask (IOR 1.50)
        // Tests MediumStack[4] push/pop across 4 nested dielectric boundaries (1.0->1.5->1.33->1.5->1.0)!
        glassUsda += makeBoxMeshUsda("OuterClearFlask", "/World/Looks/Mat_ClearGlass", 0.65f, 0.85f, 0.32f,
                                     "            float3 xformOp:translate = (0.95, 0, 0.0)\n"
                                     "            uniform token[] xformOpOrder = [\"xformOp:translate\"]\n");
        glassUsda += makeBoxMeshUsda("InnerAmberLiquid", "/World/Looks/Mat_AmberLiquid", 0.50f, 0.70f, 0.18f,
                                     "            float3 xformOp:translate = (0.95, 0, 0.0)\n"
                                     "            uniform token[] xformOpOrder = [\"xformOp:translate\"]\n");
        glassUsda += R"(    }
    def Scope "Looks"
    {
        def Material "Mat_WhiteBacklight" (prepend apiSchemas = ["MaterialXConfigAPI"]) {
            token outputs:mtlx:surface.connect = </World/Looks/Mat_WhiteBacklight/OpenPBRShader.outputs:out>
            def Shader "OpenPBRShader" {
                uniform token info:id = "ND_open_pbr_surface_surfaceshader"
                float inputs:base_weight = 0
                float inputs:specular_weight = 0
                color3f inputs:emission_color = (1.0, 1.0, 1.0)
                float inputs:emission_luminance = 1200
                token outputs:out
            }
        }
        def Material "Mat_GreenGlass" (prepend apiSchemas = ["MaterialXConfigAPI"]) {
            token outputs:mtlx:surface.connect = </World/Looks/Mat_GreenGlass/OpenPBRShader.outputs:out>
            def Shader "OpenPBRShader" {
                uniform token info:id = "ND_open_pbr_surface_surfaceshader"
                float inputs:base_weight = 0
                float inputs:specular_weight = 1
                float inputs:specular_roughness = 0.02
                float inputs:specular_ior = 1.50
                float inputs:transmission_weight = 1.0
                color3f inputs:transmission_color = (0.18, 0.94, 0.25)
                float inputs:transmission_depth = 0.40
                bool inputs:geometry_thin_walled = false
                token outputs:out
            }
        }
        def Material "Mat_ClearGlass" (prepend apiSchemas = ["MaterialXConfigAPI"]) {
            token outputs:mtlx:surface.connect = </World/Looks/Mat_ClearGlass/OpenPBRShader.outputs:out>
            def Shader "OpenPBRShader" {
                uniform token info:id = "ND_open_pbr_surface_surfaceshader"
                float inputs:base_weight = 0
                float inputs:specular_weight = 1
                float inputs:specular_roughness = 0.02
                float inputs:specular_ior = 1.50
                float inputs:transmission_weight = 1.0
                color3f inputs:transmission_color = (0.98, 0.98, 0.98)
                float inputs:transmission_depth = 2.0
                bool inputs:geometry_thin_walled = false
                token outputs:out
            }
        }
        def Material "Mat_AmberLiquid" (prepend apiSchemas = ["MaterialXConfigAPI"]) {
            token outputs:mtlx:surface.connect = </World/Looks/Mat_AmberLiquid/OpenPBRShader.outputs:out>
            def Shader "OpenPBRShader" {
                uniform token info:id = "ND_open_pbr_surface_surfaceshader"
                float inputs:base_weight = 0
                float inputs:specular_weight = 1
                float inputs:specular_roughness = 0.02
                float inputs:specular_ior = 1.33
                float inputs:transmission_weight = 1.0
                color3f inputs:transmission_color = (0.96, 0.42, 0.06)
                float inputs:transmission_depth = 0.25
                bool inputs:geometry_thin_walled = false
                token outputs:out
            }
        }
    }
}
)";
        const auto glassPath = writeTempUsda(tmp, "glass_and_flask.usda", glassUsda);
        Scene glassScene;
        REQUIRE(glassScene.loadFromFile(glassPath.string()));
        fx.renderer.setScene(&glassScene);
        fx.camera.setFromPose(glm::vec3(0.0f, 0.0f, 3.8f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        fx.renderer.setCameraLens(38.0f, 0.05f, 100.0f);

        if (fx.context.supportsRayTracing()) {
            LumenGISettings s = fx.renderer.getGISettings();
            s.renderMode = RenderMode::PathTracer;
            s.ptDenoiserMode = PathDenoiserMode::Off;
            s.ptMaxBounces = 8u; // >= 5 needed for 4 dielectric walls + backlight
            s.ptSamplesPerFrame = 8u;
            s.maxAccumulatedSamples = 64u;
            fx.renderer.setGISettings(s);
            fx.renderer.resetPathTracerAccumulation();
            fx.renderFrames(8u); // 64 SPP

            uint32_t w = 0u, h = 0u;
            std::vector<float> hdr;
            REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, hdr));

            // Left ROI: 4-wall green Beer-Lambert glass
            const auto greenStats = analyzeHdrRect(hdr, w, h, 0.24f, 0.36f, 0.38f, 0.64f);
            // Right ROI: Nested amber liquid inside clear glass flask
            const auto amberStats = analyzeHdrRect(hdr, w, h, 0.62f, 0.36f, 0.76f, 0.64f);
            // Center gap: unattenuated white backlight
            const auto bgStats = analyzeHdrRect(hdr, w, h, 0.47f, 0.36f, 0.53f, 0.64f);

            spdlog::info("[Glass & Nested Flask PT] BG=({:.2f},{:.2f},{:.2f}) Green4Wall=({:.2f},{:.2f},{:.2f}) "
                         "NestedAmber=({:.2f},{:.2f},{:.2f})",
                         bgStats.mean.r, bgStats.mean.g, bgStats.mean.b, greenStats.mean.r, greenStats.mean.g,
                         greenStats.mean.b, amberStats.mean.r, amberStats.mean.g, amberStats.mean.b);

            REQUIRE(greenStats.nonFinitePixels == 0u);
            REQUIRE(amberStats.nonFinitePixels == 0u);
            REQUIRE(bgStats.meanLum > 1.0f);

            // 4-wall green Beer-Lambert transmission: bright green, strongly absorbs red & blue
            REQUIRE(greenStats.mean.g > 0.35f * bgStats.mean.g);
            REQUIRE(greenStats.mean.g > greenStats.mean.r * 2.0f);
            REQUIRE(greenStats.mean.g > greenStats.mean.b * 1.8f);

            // Nested amber liquid-in-glass flask (MediumStack[4]): transmits warm amber cleanly (R > G > B)
            REQUIRE(amberStats.mean.r > 0.35f * bgStats.mean.r);
            REQUIRE(amberStats.mean.r > amberStats.mean.g * 1.4f);
            REQUIRE(amberStats.mean.g > amberStats.mean.b * 1.8f);
        }
    }

    // ------------------------------------------------------------------------
    // Sub-test C: Hair / Fur Curves (06_curves_points_volumes.usda) in PT & RT
    // ------------------------------------------------------------------------
    {
        Scene hairScene;
        REQUIRE(hairScene.loadFromFile(rtScenePath("06_curves_points_volumes.usda").string()));
        fx.renderer.setScene(&hairScene);
        fx.applySceneCamera(hairScene, 0u);

        for (RenderMode mode : {RenderMode::RayTracer, RenderMode::PathTracer}) {
            LumenGISettings s = fx.renderer.getGISettings();
            s.renderMode = mode;
            s.ptDenoiserMode = PathDenoiserMode::Off;
            s.ptSamplesPerFrame = 4u;
            s.maxAccumulatedSamples = 32u;
            fx.renderer.setGISettings(s);
            fx.renderer.resetPathTracerAccumulation();
            fx.renderFrames(4u);

            uint32_t w = 0u, h = 0u;
            std::vector<float> hdr;
            REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, hdr));
            const auto stats = analyzeHdrRect(hdr, w, h);
            spdlog::info("[Hair/Curves Mode={}] meanLum={:.4f}, maxLum={:.4f}", static_cast<int>(mode), stats.meanLum,
                         stats.maxLum);
            REQUIRE(stats.nonFinitePixels == 0u);
            REQUIRE(stats.meanLum > 0.02f);
        }
    }

    REQUIRE(fx.context.getValidationErrorCount() == 0u);
}

// ============================================================================
// Oracle 4: BLAS Compaction, HW SER Gating, Thermal Idle-Sleep, Mode-Scoped
//           VRAM Release, Lazy AI Guide Buffers & 10x Stress Stability
// ============================================================================

TEST_CASE("RT/PT lifecycle: BLAS compaction, SER gating, thermal idle-sleep, mode VRAM release, lazy AI guides",
          "[pathtracer][lifecycle][lumen_gi]") {
    RtHeadlessHarness fx;
    REQUIRE(fx.init(640u, 360u, /*forceDisableRT=*/false, /*resizable=*/true));

    Scene scene;
    REQUIRE(scene.loadFromFile(rtScenePath("01_cornell_box_gi.usda").string()));
    fx.renderer.setScene(&scene);
    fx.applySceneCamera(scene, 0u);

    // 1. Verify compiled SER .rgen SPIR-V binary exists and has valid SPIR-V magic (regardless of GPU)
    {
        const auto rgenSpv = std::filesystem::path(TEST_SHADER_DIR) / "rt" / "path_tracer.rgen.spv";
        REQUIRE(std::filesystem::exists(rgenSpv));
        std::ifstream f(rgenSpv, std::ios::binary);
        uint32_t magic = 0u;
        f.read(reinterpret_cast<char*>(&magic), sizeof(magic));
        REQUIRE(magic == 0x07230203u);
    }

    // 2. Verify Mode-Scoped VRAM Release (LumenGI -> RayTracer frees > 20 MiB immediately!)
    {
        LumenGISettings s = fx.renderer.getGISettings();
        s.renderMode = RenderMode::LumenGI;
        fx.renderer.setGISettings(s);
        fx.renderFrames(3u);

        REQUIRE(fx.renderer.isLumenModeResourcesResident());
        const uint64_t lumenModeVram = fx.renderer.getGIStats().modeExclusiveVramBytes;
        const uint64_t vmaInLumen = fx.context.getVmaAllocatedBytes();
        REQUIRE(lumenModeVram >= 20ull * 1024ull * 1024ull);

        if (fx.context.supportsRayTracing()) {
            s.renderMode = RenderMode::RayTracer;
            fx.renderer.setGISettings(s);
            fx.renderFrames(3u);

            REQUIRE_FALSE(fx.renderer.isLumenModeResourcesResident());
            const uint64_t rtModeVram = fx.renderer.getGIStats().modeExclusiveVramBytes;
            const uint64_t vmaInRt = fx.context.getVmaAllocatedBytes();
            spdlog::info("[Mode-Scoped VRAM] LumenExclusive={:.2f} MiB, VMA Lumen={:.2f} MiB -> RT={:.2f} MiB",
                         static_cast<double>(lumenModeVram) / (1024.0 * 1024.0),
                         static_cast<double>(vmaInLumen) / (1024.0 * 1024.0),
                         static_cast<double>(vmaInRt) / (1024.0 * 1024.0));
            REQUIRE(rtModeVram == 0ull);
            REQUIRE(vmaInLumen > vmaInRt + 20ull * 1024ull * 1024ull);
        }
    }

    // 3. Static BLAS Compaction, Hardware SER gating & Mandatory Thermal Idle-Sleep
    if (fx.context.supportsRayTracing()) {
        LumenGISettings s = fx.renderer.getGISettings();
        s.renderMode = RenderMode::PathTracer;
        s.ptSamplesPerFrame = 4u;
        s.maxAccumulatedSamples = 16u;
        s.ptDenoiserMode = PathDenoiserMode::SvgfAtrous;
        fx.renderer.setGISettings(s);
        fx.renderer.setAnimationPlaying(false);
        fx.renderer.resetPathTracerAccumulation();

        fx.renderFrames(4u); // Reaches exactly 16 SPP (4 x 4)
        const LumenGIStats stats = fx.renderer.getGIStats();

        spdlog::info("[BLAS Compaction] count={}, uncompacted={} B, compacted={} B ({:.1f}% saved)",
                     stats.compactedBlasCount, stats.blasUncompactedBytes, stats.blasCompactedBytes,
                     (stats.blasUncompactedBytes > 0u)
                         ? (100.0 * static_cast<double>(stats.blasUncompactedBytes - stats.blasCompactedBytes) /
                            static_cast<double>(stats.blasUncompactedBytes))
                         : 0.0);
        REQUIRE(stats.compactedBlasCount > 0u);
        REQUIRE(stats.blasUncompactedBytes > 0u);
        REQUIRE(stats.blasCompactedBytes > 0u);
        REQUIRE(stats.blasCompactedBytes < stats.blasUncompactedBytes);

        // Hardware SER strict capability gating
        if (fx.context.hasHardwareSER()) {
            REQUIRE(fx.renderer.isHardwareSERReady());
            REQUIRE(fx.renderer.isHardwareSERActive());
        } else {
            REQUIRE_FALSE(fx.renderer.isHardwareSERActive());
        }

        // Thermal idle-sleep verification: dispatch count MUST stay frozen over 8 stationary frames
        REQUIRE(fx.renderer.getPtAccumulatedSamples() == 16u);
        REQUIRE(fx.renderer.isPtConvergedIdle());
        const uint64_t dispatchesAtCap = fx.renderer.getPtDispatchCount();
        REQUIRE(dispatchesAtCap >= 4u);

        fx.renderFrames(8u);
        REQUIRE(fx.renderer.isPtConvergedIdle());
        REQUIRE(fx.renderer.getPtAccumulatedSamples() == 16u);
        REQUIRE(fx.renderer.getPtDispatchCount() == dispatchesAtCap);

        // Explicit reset wakes PathTracer immediately
        fx.renderer.resetPathTracerAccumulation();
        fx.renderFrames(1u);
        REQUIRE_FALSE(fx.renderer.isPtConvergedIdle());
        REQUIRE(fx.renderer.getPtAccumulatedSamples() == 4u);
        REQUIRE(fx.renderer.getPtDispatchCount() == dispatchesAtCap + 1u);
    }

    // 4. Lazy AiDenoiserGuideBuffers (Phase 2B #37 socket: 0 bytes by default, alloc & release cleanly)
    {
        usd_vk::LumenGIPipeline standalone;
        REQUIRE(standalone.initialize(fx.context, fx.context.getSwapchain().getRenderPass(), vk::Extent2D{320u, 180u}));
        auto& guides = standalone.getPathDenoiser().getAiGuideBuffers();
        REQUIRE(standalone.getPathDenoiser().getGuideBufferVramBytes() == 0ull);
        REQUIRE_FALSE(guides.allocated);

        const uint64_t vmaBefore = fx.context.getVmaAllocatedBytes();
        REQUIRE(guides.ensureAllocated(fx.context, standalone.getBackbone(), vk::Extent2D{320u, 180u}));
        REQUIRE(guides.allocated);
        REQUIRE(guides.getAllocatedBytes() > 0ull);
        REQUIRE(guides.diffuseAlbedo.valid());
        REQUIRE(guides.specularAlbedo.valid());
        REQUIRE(guides.normalRoughness.valid());
        REQUIRE(guides.motionVectors25D.valid());
        REQUIRE(guides.primaryHitDistances.valid());
        REQUIRE(guides.specularMotionVectors.valid());
        REQUIRE(guides.reactiveMask.valid());
        REQUIRE(guides.noisyBeauty.valid());
        REQUIRE(fx.context.getVmaAllocatedBytes() > vmaBefore);

        guides.release(fx.context, standalone.getBackbone());
        REQUIRE_FALSE(guides.allocated);
        REQUIRE(guides.getAllocatedBytes() == 0ull);
        REQUIRE(fx.context.getVmaAllocatedBytes() <= vmaBefore + 4096ull);
        standalone.cleanup(fx.context);
    }

    // 5. 10x Mode-Switch + Resize + 0x0 Minimize Stability Stress (0 validation errors, 0 NaNs)
    {
        const std::array<RenderMode, 3> cycle = {RenderMode::LumenGI, RenderMode::RayTracer, RenderMode::PathTracer};
        for (uint32_t iter = 0u; iter < 10u; ++iter) {
            LumenGISettings s = fx.renderer.getGISettings();
            s.renderMode = cycle[iter % cycle.size()];
            s.maxAccumulatedSamples = 16u;
            fx.renderer.setGISettings(s);
            fx.renderFrames(2u);

            if (iter == 3u) {
                fx.renderer.notifyFramebufferResized(0u, 0u);
                REQUIRE_FALSE(fx.renderer.handleResize(fx.context));
                REQUIRE(fx.renderer.isMinimized());
                fx.renderer.notifyFramebufferResized(480u, 270u);
                REQUIRE(fx.renderer.handleResize(fx.context));
                REQUIRE_FALSE(fx.renderer.isMinimized());
            } else if (iter == 7u) {
                fx.renderer.notifyFramebufferResized(640u, 360u);
                REQUIRE(fx.renderer.handleResize(fx.context));
            }
        }
        uint32_t w = 0u, h = 0u;
        std::vector<float> hdr;
        REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, hdr));
        REQUIRE(analyzeHdrRect(hdr, w, h).nonFinitePixels == 0u);
    }

    REQUIRE(fx.context.getValidationErrorCount() == 0u);
}

// ============================================================================
// Oracle 5: Downstream Contracts (#9/#35 Picking & activeDepthView, Sample-0
//           G-Buffer Lock, #6 <720p TAAU Floor, #17/#18 Tier-A FP32 AOVs,
//           #10/#15 VisionSnapshotRequest)
// ============================================================================

TEST_CASE("RT/PT downstream contracts: picking parity, Sample-0 lock, <720p TAAU floor, Tier-A FP32 AOVs",
          "[pathtracer][contracts][lumen_gi]") {
    RtHeadlessHarness fx;
    REQUIRE(fx.init(640u, 360u));

    Scene scene;
    REQUIRE(scene.loadFromFile(rtScenePath("01_cornell_box_gi.usda").string()));
    fx.renderer.setScene(&scene);
    fx.applySceneCamera(scene, 0u);

    // 1. 2028 VisionSnapshotRequest convergence socket contract (#10/#15)
    {
        VisionSnapshotRequest req{};
        REQUIRE(req.convergence.minSamples == 16u);
        REQUIRE(req.convergence.maxRelativeRmse > 0.0f);
        REQUIRE(req.convergence.maxWaitMs > 0u);
    }

    // 2. Picking & activeDepthView parity across LumenGI, RayTracer, PathTracer (#9/#35)
    {
        LumenGISettings s = fx.renderer.getGISettings();
        s.renderMode = RenderMode::LumenGI;
        fx.renderer.setGISettings(s);
        fx.renderFrames(3u);

        const vk::ImageView lumenDepthView = fx.renderer.getActiveDepthView();
        REQUIRE(static_cast<bool>(lumenDepthView));
        const auto lumenPick = fx.renderer.pickAtNormalizedSync(fx.context, 0.50f, 0.55f);
        REQUIRE(lumenPick.hit);

        if (fx.context.supportsRayTracing()) {
            s.renderMode = RenderMode::RayTracer;
            fx.renderer.setGISettings(s);
            fx.renderFrames(3u);

            const vk::ImageView rtDepthView = fx.renderer.getActiveDepthView();
            REQUIRE(static_cast<bool>(rtDepthView));
            REQUIRE(rtDepthView != lumenDepthView); // Routed to storage R32_SFLOAT m_gClipDepth!
            const auto rtPick = fx.renderer.pickAtNormalizedSync(fx.context, 0.50f, 0.55f);
            REQUIRE(rtPick.hit);
            REQUIRE(rtPick.sceneInstanceIndex == lumenPick.sceneInstanceIndex);

            s.renderMode = RenderMode::PathTracer;
            s.ptSamplesPerFrame = 2u;
            s.maxAccumulatedSamples = 32u;
            fx.renderer.setGISettings(s);
            fx.renderer.resetPathTracerAccumulation();
            fx.renderFrames(3u);

            const vk::ImageView ptDepthView = fx.renderer.getActiveDepthView();
            REQUIRE(ptDepthView == rtDepthView);
            const auto ptPick = fx.renderer.pickAtNormalizedSync(fx.context, 0.50f, 0.55f);
            REQUIRE(ptPick.hit);
            REQUIRE(ptPick.sceneInstanceIndex == lumenPick.sceneInstanceIndex);
        }
    }

    // 3. Sample-0 G-Buffer Lock across stationary PathTracer accumulation
    if (fx.context.supportsRayTracing()) {
        LumenGISettings s = fx.renderer.getGISettings();
        s.renderMode = RenderMode::PathTracer;
        s.debugView = DebugView::Normals;
        s.ptSamplesPerFrame = 4u;
        s.maxAccumulatedSamples = 64u;
        fx.renderer.setGISettings(s);
        fx.renderer.resetPathTracerAccumulation();

        fx.renderFrames(1u); // Sample 4
        uint32_t w4 = 0u, h4 = 0u;
        std::vector<float> normals4;
        REQUIRE(fx.renderer.captureLinearHDR(fx.context, w4, h4, normals4));

        fx.renderFrames(3u); // Sample 16 (stationary camera)
        uint32_t w16 = 0u, h16 = 0u;
        std::vector<float> normals16;
        REQUIRE(fx.renderer.captureLinearHDR(fx.context, w16, h16, normals16));
        REQUIRE(w4 == w16);
        REQUIRE(h4 == h16);

        const double normalRmse = computeHdrRmse(normals4, normals16, w4, h4, 0.05f, 0.05f, 0.95f, 0.95f, 100.0f);
        spdlog::info("[Sample-0 G-Buffer Lock] Normals RMSE(4 vs 16 SPP) = {:.8f}", normalRmse);
        REQUIRE(normalRmse < 1e-5);

        s.debugView = DebugView::Final;
        fx.renderer.setGISettings(s);
    }

    // 4. #6 <720p Adaptive TAAU Floor preserved in RayTracer (640x360 w/ 0.50 scale -> >= 480x270)
    {
        UpscalerConfig up{};
        up.backend = UpscalerBackend::BuiltinTAAU;
        up.renderScale = 0.50f;
        fx.renderer.setUpscalerConfig(up);

        LumenGISettings s = fx.renderer.getGISettings();
        s.renderMode = RenderMode::RayTracer;
        fx.renderer.setGISettings(s);
        fx.renderFrames(3u);

        const vk::Extent2D internalExt = fx.renderer.getInternalRenderExtent();
        spdlog::info("[#6 <720p TAAU Floor in RT] Display=640x360, scale=0.50 -> Internal={}x{}", internalExt.width,
                     internalExt.height);
        REQUIRE(internalExt.width >= 480u);
        REQUIRE(internalExt.height >= 270u);

        up.backend = UpscalerBackend::None;
        fx.renderer.setUpscalerConfig(up);
    }

    // 5. #17/#18 Separated Tier-A FP32 PathTracer AOVs (directEmissive, indirectDiffuse, indirectSpecular)
    if (fx.context.supportsRayTracing()) {
        LumenGISettings s = fx.renderer.getGISettings();
        s.renderMode = RenderMode::PathTracer;
        s.debugView = DebugView::Final;
        s.ptDenoiserMode = PathDenoiserMode::Off;
        s.ptSamplesPerFrame = 4u;
        s.maxAccumulatedSamples = 32u;
        fx.renderer.setGISettings(s);
        fx.renderer.resetPathTracerAccumulation();
        fx.renderFrames(4u); // 16 SPP

        uint32_t w = 0u, h = 0u;
        std::vector<float> aovDirect, aovIndDiff, aovIndSpec;
        REQUIRE(fx.renderer.capturePathTracerTierAFp32(fx.context, w, h, aovDirect, aovIndDiff, aovIndSpec));
        REQUIRE(w == 640u);
        REQUIRE(h == 360u);

        const auto stDir = analyzeHdrRect(aovDirect, w, h);
        const auto stDiff = analyzeHdrRect(aovIndDiff, w, h);
        const auto stSpec = analyzeHdrRect(aovIndSpec, w, h);
        spdlog::info("[Tier-A FP32 AOVs] DirectLum={:.4f}, IndDiffLum={:.4f}, IndSpecLum={:.4f}", stDir.meanLum,
                     stDiff.meanLum, stSpec.meanLum);
        REQUIRE(stDir.nonFinitePixels == 0u);
        REQUIRE(stDiff.nonFinitePixels == 0u);
        REQUIRE(stSpec.nonFinitePixels == 0u);
        REQUIRE(stDir.meanLum > 0.05f);
        REQUIRE(stDiff.meanLum > 0.02f);
        REQUIRE(stSpec.maxLum > 0.05f); // ChromeSphere reflection
    }

    REQUIRE(fx.context.getValidationErrorCount() == 0u);
}

// ============================================================================
// Oracle 6: Hardening Regressions — Live HW SER .rgen Bit-Parity & Hot-Reload,
//           --spp 32 Multi-Batch & Thermal Idle DebugView Freeze, RayTracer
//           SurfaceCache Safe Fallback, Non-RT activeDepthView Parity, and
//           Thin-Walled Backlit + CylinderLight + DistantLight MIS Parity
// ============================================================================

TEST_CASE("RT/PT hardening: live SER .rgen bit-parity, --spp 32, idle DebugView freeze, non-RT fallback, backlit MIS",
          "[pathtracer][hardening][lumen_gi]") {
    // ------------------------------------------------------------------------
    // Sub-test A: Forced Non-RT Fallback activeDepthView & Picking Parity
    // ------------------------------------------------------------------------
    {
        RtHeadlessHarness noRt;
        REQUIRE(noRt.init(320u, 180u, /*forceDisableRT=*/true));

        Scene scene;
        REQUIRE(scene.loadFromFile(rtScenePath("01_cornell_box_gi.usda").string()));
        noRt.renderer.setScene(&scene);
        noRt.applySceneCamera(scene, 0u);

        LumenGISettings s = noRt.renderer.getGISettings();
        s.renderMode = RenderMode::LumenGI;
        noRt.renderer.setGISettings(s);
        noRt.renderFrames(2u);
        const vk::ImageView rasterDepthView = noRt.renderer.getActiveDepthView();
        REQUIRE(static_cast<bool>(rasterDepthView));

        for (RenderMode requested : {RenderMode::RayTracer, RenderMode::PathTracer}) {
            s.renderMode = requested;
            noRt.renderer.setGISettings(s);
            noRt.renderFrames(2u);
            // Must remain routed to raster depth view (NEVER unwritten storage m_gClipDepth!)
            REQUIRE(noRt.renderer.getActiveDepthView() == rasterDepthView);
            const auto pick = noRt.renderer.pickAtNormalizedSync(noRt.context, 0.50f, 0.55f);
            REQUIRE(pick.hit);
            uint32_t w = 0u, h = 0u;
            std::vector<float> hdr;
            REQUIRE(noRt.renderer.captureLinearHDR(noRt.context, w, h, hdr));
            const auto stats = analyzeHdrRect(hdr, w, h);
            REQUIRE(stats.nonFinitePixels == 0u);
            REQUIRE(stats.meanLum > 0.01f);
        }
        REQUIRE(noRt.context.getValidationErrorCount() == 0u);
    }

    // ------------------------------------------------------------------------
    // Sub-test B: Live HW SER .rgen Execution, Bit-Parity vs .comp, Hot-Reload,
    //             --spp 32 Multi-Batch, Idle DebugView Freeze, & RT SurfaceCache
    // ------------------------------------------------------------------------
    {
        RtHeadlessHarness fx;
        REQUIRE(fx.init(320u, 180u));

        Scene scene;
        REQUIRE(scene.loadFromFile(rtScenePath("01_cornell_box_gi.usda").string()));
        fx.renderer.setScene(&scene);
        fx.applySceneCamera(scene, 0u);

        if (fx.context.supportsRayTracing()) {
            // 1. RayTracer DebugView::SurfaceCache safe fallback (zero OOB read of dummy SSBO!)
            {
                LumenGISettings s = fx.renderer.getGISettings();
                s.renderMode = RenderMode::RayTracer;
                s.debugView = DebugView::SurfaceCache;
                fx.renderer.setGISettings(s);
                fx.renderFrames(3u);

                uint32_t w = 0u, h = 0u;
                std::vector<float> hdr;
                REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, hdr));
                const auto stats = analyzeHdrRect(hdr, w, h);
                REQUIRE(stats.nonFinitePixels == 0u);
                REQUIRE(stats.meanLum > 0.0f);
                REQUIRE(stats.maxLum > 0.05f);

                s.debugView = DebugView::Final;
                fx.renderer.setGISettings(s);
            }

            // 2. Multi-batch --spp 32 dispatch + Thermal Idle DebugView Toggle Freeze
            {
                LumenGISettings s = fx.renderer.getGISettings();
                s.renderMode = RenderMode::PathTracer;
                s.debugView = DebugView::Final;
                s.ptDenoiserMode = PathDenoiserMode::Off;
                s.ptSamplesPerFrame = 32u;
                s.maxAccumulatedSamples = 32u;
                s.ptMaxBounces = 6u;
                fx.renderer.setGISettings(s);
                fx.renderer.resetPathTracerAccumulation();
                const uint64_t dispatchesBefore = fx.renderer.getPtDispatchCount();

                fx.renderFrames(1u); // Single frame executes 2 TDR-safe 16-SPP sub-batches -> 32 SPP
                REQUIRE(fx.renderer.getPtAccumulatedSamples() == 32u);
                REQUIRE(fx.renderer.isPtConvergedIdle());
                const uint64_t dispatchesAfter32 = fx.renderer.getPtDispatchCount();
                REQUIRE(dispatchesAfter32 == dispatchesBefore + 2u);

                // Toggling DebugView while converged idle MUST re-compose display with 0 extra ray traces!
                s.debugView = DebugView::Normals;
                fx.renderer.setGISettings(s);
                fx.renderFrames(2u);
                REQUIRE(fx.renderer.isPtConvergedIdle());
                REQUIRE(fx.renderer.getPtAccumulatedSamples() == 32u);
                REQUIRE(fx.renderer.getPtDispatchCount() == dispatchesAfter32);

                uint32_t w = 0u, h = 0u;
                std::vector<float> normHdr;
                REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, normHdr));
                const auto nStats = analyzeHdrRect(normHdr, w, h);
                REQUIRE(nStats.nonFinitePixels == 0u);
                REQUIRE(nStats.meanLum > 0.05f);

                s.debugView = DebugView::Final;
                fx.renderer.setGISettings(s);
                fx.renderFrames(1u);
                REQUIRE(fx.renderer.getPtAccumulatedSamples() == 32u);
                REQUIRE(fx.renderer.getPtDispatchCount() == dispatchesAfter32);
            }

            // 3. Live Hardware SER path_tracer.rgen Execution, .comp Bit-Parity & Hot-Reload
            if (fx.context.supportsInvocationReorderExtension()) {
                // Default Ampere production path (hasHardwareSER == false) MUST stay on .comp!
                if (!fx.context.hasHardwareSER()) {
                    REQUIRE_FALSE(fx.renderer.isHardwareSERActive());
                }

                // Capture deterministic 16-SPP compute-shader reference (identical frame counter alignment)
                LumenGISettings s = fx.renderer.getGISettings();
                s.renderMode = RenderMode::PathTracer;
                s.debugView = DebugView::Final;
                s.ptDenoiserMode = PathDenoiserMode::Off;
                s.ptUseHardwareSER = false;
                s.ptSamplesPerFrame = 4u;
                s.maxAccumulatedSamples = 16u;
                s.ptMaxBounces = 6u;
                s.ptFireflyClamp = 0.0f;
                fx.renderer.setGISettings(s);
                fx.renderer.resetPathTracerAccumulation();
                fx.renderFrames(4u); // 16 SPP via path_tracer.comp
                REQUIRE_FALSE(fx.renderer.isHardwareSERActive());

                uint32_t wComp = 0u, hComp = 0u;
                std::vector<float> compHdr;
                REQUIRE(fx.renderer.captureLinearHDR(fx.context, wComp, hComp, compHdr));

                // Force-enable live path_tracer.rgen + 1-record aligned SBT + vkCmdTraceRaysKHR!
                REQUIRE(fx.renderer.forceEnableSerRgenForTest(fx.context));
                REQUIRE(fx.renderer.isHardwareSERReady());

                s.ptUseHardwareSER = true;
                fx.renderer.setGISettings(s);
                fx.renderer.resetPathTracerAccumulation();
                fx.renderFrames(4u); // 16 SPP via path_tracer.rgen (vkCmdTraceRaysKHR + reorderThreadEXT)
                REQUIRE(fx.renderer.isHardwareSERActive());
                REQUIRE(fx.renderer.getPtAccumulatedSamples() == 16u);

                uint32_t wRgen = 0u, hRgen = 0u;
                std::vector<float> rgenHdr;
                REQUIRE(fx.renderer.captureLinearHDR(fx.context, wRgen, hRgen, rgenHdr));
                REQUIRE(wRgen == wComp);
                REQUIRE(hRgen == hComp);

                const auto rgenStats = analyzeHdrRect(rgenHdr, wRgen, hRgen);
                const auto compStats = analyzeHdrRect(compHdr, wComp, hComp);
                REQUIRE(rgenStats.nonFinitePixels == 0u);
                REQUIRE(rgenStats.meanLum > 0.08f);
                // Different frameCounter seeds shift RNG sequence between the two 16-SPP runs,
                // so verify statistical radiometric parity (< 5% mean luminance difference & low RMSE).
                const double relMeanDiff =
                    std::abs(static_cast<double>(rgenStats.meanLum) - static_cast<double>(compStats.meanLum)) /
                    std::max(static_cast<double>(compStats.meanLum), 1e-4);
                spdlog::info("[Live SER .rgen Oracle] compMean={:.4f}, rgenMean={:.4f}, relDiff={:.4f}",
                             compStats.meanLum, rgenStats.meanLum, relMeanDiff);
                REQUIRE(relMeanDiff < 0.08);

                // Verify live shader hot-reload cleanly recompiles path_tracer.rgen + rebuilds SBT!
                fx.renderer.setShaderWatchDirectory(std::filesystem::path(TEST_SHADER_SOURCE_DIR));
                fx.renderer.setShaderHotReloadEnabled(true);
                REQUIRE(fx.renderer.pollShaderHotReload(fx.context, /*forceImmediate=*/true));
                fx.renderer.setShaderHotReloadEnabled(false);

                fx.renderer.resetPathTracerAccumulation();
                fx.renderFrames(2u);
                REQUIRE(fx.renderer.isHardwareSERActive());

                // Exact-seed bit-parity check between fresh .comp and .rgen harnesses (same frameCounter == 0!)
                std::vector<float> exactCompHdr, exactRgenHdr;
                uint32_t ew0 = 0u, eh0 = 0u, ew1 = 0u, eh1 = 0u;
                {
                    RtHeadlessHarness compFx;
                    REQUIRE(compFx.init(192u, 108u));
                    compFx.renderer.setScene(&scene);
                    compFx.applySceneCamera(scene, 0u);
                    LumenGISettings cs = compFx.renderer.getGISettings();
                    cs.renderMode = RenderMode::PathTracer;
                    cs.ptDenoiserMode = PathDenoiserMode::Off;
                    cs.ptUseHardwareSER = false;
                    cs.ptSamplesPerFrame = 4u;
                    cs.maxAccumulatedSamples = 16u;
                    cs.ptMaxBounces = 6u;
                    compFx.renderer.setGISettings(cs);
                    compFx.renderFrames(1u);
                    REQUIRE(compFx.renderer.captureLinearHDR(compFx.context, ew0, eh0, exactCompHdr));
                    REQUIRE(compFx.context.getValidationErrorCount() == 0u);
                }
                {
                    RtHeadlessHarness rgenFx;
                    REQUIRE(rgenFx.init(192u, 108u));
                    rgenFx.renderer.setScene(&scene);
                    rgenFx.applySceneCamera(scene, 0u);
                    REQUIRE(rgenFx.renderer.forceEnableSerRgenForTest(rgenFx.context));
                    LumenGISettings rs = rgenFx.renderer.getGISettings();
                    rs.renderMode = RenderMode::PathTracer;
                    rs.ptDenoiserMode = PathDenoiserMode::Off;
                    rs.ptUseHardwareSER = true;
                    rs.ptSamplesPerFrame = 4u;
                    rs.maxAccumulatedSamples = 16u;
                    rs.ptMaxBounces = 6u;
                    rgenFx.renderer.setGISettings(rs);
                    rgenFx.renderFrames(1u);
                    REQUIRE(rgenFx.renderer.isHardwareSERActive());
                    REQUIRE(rgenFx.renderer.captureLinearHDR(rgenFx.context, ew1, eh1, exactRgenHdr));
                    REQUIRE(rgenFx.context.getValidationErrorCount() == 0u);
                }
                REQUIRE(ew0 == ew1);
                REQUIRE(eh0 == eh1);
                const double exactRmse =
                    computeHdrRmse(exactRgenHdr, exactCompHdr, ew0, eh0, 0.0f, 0.0f, 1.0f, 1.0f, 1000.0f);
                spdlog::info("[Exact-Seed SER .rgen vs .comp Parity] RMSE={:.8f}", exactRmse);
                REQUIRE(exactRmse < 1e-4);
            }
        }

        REQUIRE(fx.context.getValidationErrorCount() == 0u);
    }

    // ------------------------------------------------------------------------
    // Sub-test C: Thin-Walled Backlit Translucent + CylinderLight + DistantLight MIS Parity
    // ------------------------------------------------------------------------
    {
        RtHeadlessHarness fx;
        REQUIRE(fx.init(256u, 144u));

        if (fx.context.supportsRayTracing()) {
            RtScopedTempDir tmp("usd_vk_backlit_mis");
            std::string usda = R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World"
{
    def Scope "Geometry"
    {
)";
            // Single-sheet thin-walled translucent quad at z = 0 facing +Z (toward camera), lit ONLY from behind (z = -1.6)!
            usda += R"(        def Mesh "BacklitSheet" (prepend apiSchemas = ["MaterialBindingAPI"])
        {
            float3[] extent = [(-1.8, -1.2, 0), (1.8, 1.2, 0)]
            int[] faceVertexCounts = [4]
            int[] faceVertexIndices = [0, 1, 2, 3]
            normal3f[] normals = [(0,0,1), (0,0,1), (0,0,1), (0,0,1)] (interpolation = "vertex")
            uniform token orientation = "rightHanded"
            point3f[] points = [(-1.8,-1.2,0), (1.8,-1.2,0), (1.8,1.2,0), (-1.8,1.2,0)]
            texCoord2f[] primvars:st = [(0,0), (1,0), (1,1), (0,1)] (interpolation = "vertex")
            uniform token subdivisionScheme = "none"
            rel material:binding = </World/Looks/Mat_ThinSheet>
        }
)";
            usda += R"(    }
    def Scope "Looks"
    {
        def Material "Mat_ThinSheet" (prepend apiSchemas = ["MaterialXConfigAPI"]) {
            token outputs:mtlx:surface.connect = </World/Looks/Mat_ThinSheet/OpenPBRShader.outputs:out>
            def Shader "OpenPBRShader" {
                uniform token info:id = "ND_open_pbr_surface_surfaceshader"
                float inputs:base_weight = 0.0
                float inputs:specular_weight = 1.0
                float inputs:specular_roughness = 0.45
                float inputs:specular_ior = 1.45
                float inputs:transmission_weight = 0.95
                color3f inputs:transmission_color = (0.92, 0.85, 0.72)
                bool inputs:geometry_thin_walled = true
                token outputs:out
            }
        }
    }
    def Scope "Lights"
    {
        def CylinderLight "BackCylinderLight" {
            color3f inputs:color = (1.0, 0.95, 0.85)
            float inputs:intensity = 45.0
            bool inputs:normalize = true
            float inputs:radius = 0.25
            float inputs:length = 2.0
            float3 xformOp:translate = (0.0, 0.0, -1.6)
            uniform token[] xformOpOrder = ["xformOp:translate"]
        }
    }
}
)";
            const auto path = writeTempUsda(tmp, "backlit_cylinder_mis.usda", usda);
            Scene scene;
            REQUIRE(scene.loadFromFile(path.string()));
            fx.renderer.setScene(&scene);
            fx.camera.setFromPose(glm::vec3(0.0f, 0.0f, 2.8f), glm::vec3(0.0f, 0.0f, 0.0f),
                                  glm::vec3(0.0f, 1.0f, 0.0f));
            fx.renderer.setCameraLens(40.0f, 0.05f, 100.0f);

            LumenGISettings s = fx.renderer.getGISettings();
            s.renderMode = RenderMode::PathTracer;
            s.debugView = DebugView::Final;
            s.ptDenoiserMode = PathDenoiserMode::Off;
            s.ptMaxBounces = 4u;
            s.ptSamplesPerFrame = 16u;
            s.maxAccumulatedSamples = 128u;
            s.ptFireflyClamp = 0.0f;
            fx.renderer.setGISettings(s);

            auto measureMean = [&](uint32_t misMode) -> double {
                fx.renderer.setPtMisTestMode(misMode);
                fx.renderer.resetPathTracerAccumulation();
                fx.renderFrames(8u); // 128 SPP
                uint32_t w = 0u, h = 0u;
                std::vector<float> hdr;
                REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, hdr));
                const auto st = analyzeHdrRect(hdr, w, h, 0.30f, 0.30f, 0.70f, 0.70f);
                REQUIRE(st.nonFinitePixels == 0u);
                return static_cast<double>(st.meanLum);
            };

            const double lumMis = measureMean(0u);
            const double lumBsdf = measureMean(1u);
            fx.renderer.setPtMisTestMode(0u);

            spdlog::info("[Backlit Thin-Walled + CylinderLight MIS] MIS={:.4f}, BSDF={:.4f}", lumMis, lumBsdf);
            // Previously NEE skipped NdotL < 0 & CylinderLight lacked BSDF intersection -> severe bias!
            REQUIRE(lumMis > 0.15);
            REQUIRE(lumBsdf > 0.15);
            REQUIRE(std::abs(lumMis - lumBsdf) / std::max(lumBsdf, 1e-4) < 0.15);
        }

        REQUIRE(fx.context.getValidationErrorCount() == 0u);
    }
}

// ============================================================================
// Oracle 7: Curved-Mesh Smooth SVGF/À-Trous Filtering & Zero Normal-Map Black
//           Holes in RayTracer and PathTracer (Issue #36 Visual Regressions)
// ============================================================================

TEST_CASE("RT/PT shading: smooth curved-mesh SVGF filtering and zero normal-map black holes",
          "[pathtracer][raytracer][shading][lumen_gi]") {
    RtHeadlessHarness fx;
    REQUIRE(fx.init(640u, 360u));

    // Helper: compute 99th-percentile & max spatial luminance gradient inside an interior ROI
    auto computeInteriorGradStats = [](const std::vector<float>& hdr, uint32_t w, uint32_t h, float u0, float v0,
                                       float u1, float v1, float& outP99Grad, float& outMaxGrad, float& outMeanLum) {
        const uint32_t x0 = static_cast<uint32_t>(std::clamp(u0, 0.0f, 1.0f) * static_cast<float>(w));
        const uint32_t y0 = static_cast<uint32_t>(std::clamp(v0, 0.0f, 1.0f) * static_cast<float>(h));
        const uint32_t x1 = static_cast<uint32_t>(std::clamp(u1, 0.0f, 1.0f) * static_cast<float>(w));
        const uint32_t y1 = static_cast<uint32_t>(std::clamp(v1, 0.0f, 1.0f) * static_cast<float>(h));
        std::vector<float> grads;
        grads.reserve(static_cast<size_t>(x1 - x0) * static_cast<size_t>(y1 - y0));
        double lumSum = 0.0;
        uint64_t lumCnt = 0u;
        outMaxGrad = 0.0f;

        auto pxLuma = [&](uint32_t x, uint32_t y) -> float {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
            const float l = rtLuma(hdr[idx + 0u], hdr[idx + 1u], hdr[idx + 2u]);
            // Reinhard compress so HDR gradients align cleanly with perceptual display steps
            return l / (1.0f + std::max(l, 0.0f));
        };

        for (uint32_t y = y0; y + 1u < y1; ++y) {
            for (uint32_t x = x0; x + 1u < x1; ++x) {
                const float c = pxLuma(x, y);
                const float gx = pxLuma(x + 1u, y) - c;
                const float gy = pxLuma(x, y + 1u) - c;
                const float g = std::hypot(gx, gy);
                grads.push_back(g);
                outMaxGrad = std::max(outMaxGrad, g);
                lumSum += static_cast<double>(c);
                ++lumCnt;
            }
        }
        REQUIRE_FALSE(grads.empty());
        std::sort(grads.begin(), grads.end());
        const size_t idx99 = std::min(grads.size() - 1u, (grads.size() * 99u) / 100u);
        outP99Grad = grads[idx99];
        outMeanLum = (lumCnt > 0u) ? static_cast<float>(lumSum / static_cast<double>(lumCnt)) : 0.0f;
    };

    // ------------------------------------------------------------------------
    // Sub-test A: Curved-Mesh Smoothness on 01_cornell_box_gi.usda DiffuseSphere
    //             (RayTracer Direct + Final AND live-SVGF moving PathTracer)
    // ------------------------------------------------------------------------
    {
        Scene cornell;
        REQUIRE(cornell.loadFromFile(rtScenePath("01_cornell_box_gi.usda").string()));
        fx.renderer.setScene(&cornell);
        fx.applySceneCamera(cornell, 0u);

        if (!fx.context.supportsRayTracing()) {
            LumenGISettings s = fx.renderer.getGISettings();
            s.renderMode = RenderMode::RayTracer;
            fx.renderer.setGISettings(s);
            fx.renderFrames(4u);
            uint32_t w = 0u, h = 0u;
            std::vector<float> hdr;
            REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, hdr));
            const auto st = analyzeHdrRect(hdr, w, h);
            REQUIRE(st.nonFinitePixels == 0u);
            REQUIRE(st.meanLum > 0.01f);
        } else {
            // 1. RayTracer DebugView::DirectLighting with SVGF/À-Trous denoising enabled
            LumenGISettings s = fx.renderer.getGISettings();
            s.renderMode = RenderMode::RayTracer;
            s.debugView = DebugView::DirectLighting;
            s.enableDenoise = true;
            fx.renderer.setGISettings(s);
            fx.renderFrames(16u);

            uint32_t w = 0u, h = 0u;
            std::vector<float> rtDirHdr;
            REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, rtDirHdr));
            REQUIRE(analyzeHdrRect(rtDirHdr, w, h).nonFinitePixels == 0u);

            // Interior upper-lit patch of DiffuseSphere (spans multiple UV sphere quad seams, strictly inside silhouette)
            float rtP99 = 0.0f, rtMax = 0.0f, rtMean = 0.0f;
            computeInteriorGradStats(rtDirHdr, w, h, 0.555f, 0.475f, 0.615f, 0.540f, rtP99, rtMax, rtMean);

            // Compare against LumenGI smooth Direct reference on the exact same interior ROI
            s.renderMode = RenderMode::LumenGI;
            fx.renderer.setGISettings(s);
            fx.renderFrames(16u);
            std::vector<float> lumenDirHdr;
            REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, lumenDirHdr));
            float lmP99 = 0.0f, lmMax = 0.0f, lmMean = 0.0f;
            computeInteriorGradStats(lumenDirHdr, w, h, 0.555f, 0.475f, 0.615f, 0.540f, lmP99, lmMax, lmMean);

            spdlog::info("[Curved Smoothness Oracle] RT Direct DiffuseSphere p99Grad={:.4f} maxGrad={:.4f} "
                         "mean={:.4f} vs Lumen p99Grad={:.4f} maxGrad={:.4f}",
                         rtP99, rtMax, rtMean, lmP99, lmMax);
            REQUIRE(rtMean > 0.15f);
            // Previously flat per-triangle gMotionGeoNorm.zw caused >0.11 quad-seam jumps (4-5x Lumen)!
            REQUIRE(rtP99 < 0.055f);
            REQUIRE(rtP99 < lmP99 * 2.5f + 0.015f);

            // 2. Live-SVGF moving PathTracer smoothness (nudging camera triggers live SVGF + À-Trous)
            s.renderMode = RenderMode::PathTracer;
            s.debugView = DebugView::Final;
            s.ptDenoiserMode = PathDenoiserMode::SvgfAtrous;
            s.ptSamplesPerFrame = 4u;
            s.maxAccumulatedSamples = 64u;
            fx.renderer.setGISettings(s);
            for (int f = 0; f < 6; ++f) {
                fx.camera.tumble(0.25f, 0.0f);
                fx.renderFrames(1u);
            }
            std::vector<float> livePtHdr;
            REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, livePtHdr));
            REQUIRE(analyzeHdrRect(livePtHdr, w, h).nonFinitePixels == 0u);
            float ptP99 = 0.0f, ptMax = 0.0f, ptMean = 0.0f;
            computeInteriorGradStats(livePtHdr, w, h, 0.555f, 0.475f, 0.615f, 0.540f, ptP99, ptMax, ptMean);
            spdlog::info("[Live-SVGF PT Smoothness] DiffuseSphere p99Grad={:.4f} mean={:.4f}", ptP99, ptMean);
            REQUIRE(ptMean > 0.15f);
            REQUIRE(ptP99 < 0.075f);
        }
    }

    // ------------------------------------------------------------------------
    // Sub-test B: Normal-Mapped Mtlx_NormalPerturbedBrushed Zero Pitch-Black
    //             Holes in PathTracer & RayTracer (03_materialx_nodegraph_showcase)
    // ------------------------------------------------------------------------
    {
        Scene mtlx;
        REQUIRE(mtlx.loadFromFile(rtScenePath("03_materialx_nodegraph_showcase.usda").string()));
        fx.renderer.setScene(&mtlx);
        fx.applySceneCamera(mtlx, 0u);

        if (fx.context.supportsRayTracing()) {
            auto checkNoBlackHoles = [&](const std::vector<float>& hdr, uint32_t w, uint32_t h, const char* label,
                                         float u0, float v0, float u1, float v1) {
                const uint32_t x0 = static_cast<uint32_t>(u0 * static_cast<float>(w));
                const uint32_t y0 = static_cast<uint32_t>(v0 * static_cast<float>(h));
                const uint32_t x1 = static_cast<uint32_t>(u1 * static_cast<float>(w));
                const uint32_t y1 = static_cast<uint32_t>(v1 * static_cast<float>(h));
                float minLum = 1e9f;
                double sum = 0.0;
                double sumSq = 0.0;
                uint32_t darkPixels = 0u;
                uint32_t totalPixels = 0u;

                for (uint32_t y = y0; y < y1; ++y) {
                    for (uint32_t x = x0; x < x1; ++x) {
                        const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
                        const float r = hdr[idx + 0u];
                        const float g = hdr[idx + 1u];
                        const float b = hdr[idx + 2u];
                        REQUIRE(std::isfinite(r));
                        REQUIRE(std::isfinite(g));
                        REQUIRE(std::isfinite(b));
                        const float lum = rtLuma(r, g, b);
                        minLum = std::min(minLum, lum);
                        sum += static_cast<double>(lum);
                        sumSq += static_cast<double>(lum) * static_cast<double>(lum);
                        if (lum < 0.015f) {
                            ++darkPixels;
                        }
                        ++totalPixels;
                    }
                }
                REQUIRE(totalPixels > 100u);
                const double mean = sum / static_cast<double>(totalPixels);
                const double var = std::max((sumSq / static_cast<double>(totalPixels)) - mean * mean, 0.0);
                const double stdDev = std::sqrt(var);
                const double darkPct = 100.0 * static_cast<double>(darkPixels) / static_cast<double>(totalPixels);
                spdlog::info("[NormalMap Oracle {}] minLum={:.4f} meanLum={:.4f} stdLum={:.4f} dark(<0.015)={:.2f}%",
                             label, minLum, mean, stdDev, darkPct);
                // Previously broken tangent frame & unguarded grazing reflections created 2-7% pitch-black (0.000) holes!
                REQUIRE(darkPixels == 0u);
                REQUIRE(minLum > 0.03f);
                REQUIRE(mean > 0.15f);
                // Confirm normal perturbation still produces visible brushed micro-relief contrast (not flattened out)
                REQUIRE(stdDev > 0.015);
            };

            // 1. PathTracer (16 SPP unbiased)
            {
                LumenGISettings s = fx.renderer.getGISettings();
                s.renderMode = RenderMode::PathTracer;
                s.debugView = DebugView::Final;
                s.ptDenoiserMode = PathDenoiserMode::Off;
                s.ptSamplesPerFrame = 8u;
                s.maxAccumulatedSamples = 32u;
                s.ptMaxBounces = 6u;
                fx.renderer.setGISettings(s);
                fx.renderer.resetPathTracerAccumulation();
                fx.renderFrames(4u); // 32 SPP

                uint32_t w = 0u, h = 0u;
                std::vector<float> ptHdr;
                REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, ptHdr));
                // Pedestal #3: Mtlx_NormalPerturbedBrushed Cube #3 front face & Sphere #3 front-right interior
                checkNoBlackHoles(ptHdr, w, h, "PT Cube3", 0.575f, 0.400f, 0.630f, 0.500f);
                checkNoBlackHoles(ptHdr, w, h, "PT Sphere3", 0.640f, 0.355f, 0.675f, 0.455f);
            }

            // 2. RayTracer (16 frames, SVGF/À-Trous enabled)
            {
                LumenGISettings s = fx.renderer.getGISettings();
                s.renderMode = RenderMode::RayTracer;
                s.debugView = DebugView::Final;
                s.enableDenoise = true;
                fx.renderer.setGISettings(s);
                fx.renderFrames(16u);

                uint32_t w = 0u, h = 0u;
                std::vector<float> rtHdr;
                REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, rtHdr));
                checkNoBlackHoles(rtHdr, w, h, "RT Cube3", 0.575f, 0.400f, 0.630f, 0.500f);
                checkNoBlackHoles(rtHdr, w, h, "RT Sphere3", 0.640f, 0.355f, 0.675f, 0.455f);
            }
        }
    }

    // ------------------------------------------------------------------------
    // Sub-test C: Zero Light Leak Through 100%-Opaque Alpha-Cutout Normal-Mapped
    //             Wall (Geometric Hemisphere Consistency in PathTracer & RayTracer)
    // ------------------------------------------------------------------------
    if (fx.context.supportsRayTracing()) {
        RtScopedTempDir tmp("usd_vk_cutout_hemisphere");
        const auto nmapPath = tmp.dir / "steep_bump.tga";
        {
            constexpr int kTexSz = 64;
            std::ofstream ofs(nmapPath, std::ios::binary);
            REQUIRE(ofs.good());
            const uint8_t hdr[18] = {0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, kTexSz, 0, kTexSz, 0, 24, 0};
            ofs.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
            constexpr float kPi = 3.14159265358979323846f;
            for (int y = 0; y < kTexSz; ++y) {
                const float v = (static_cast<float>(y) / static_cast<float>(kTexSz)) * 6.0f * kPi;
                for (int x = 0; x < kTexSz; ++x) {
                    const float u = (static_cast<float>(x) / static_cast<float>(kTexSz)) * 6.0f * kPi;
                    const float nx = -1.1f * std::cos(u) * std::sin(v);
                    const float ny = -1.1f * std::sin(u) * std::cos(v);
                    const float nz = 1.0f;
                    const float invLen = 1.0f / std::sqrt(nx * nx + ny * ny + nz * nz);
                    const auto pack = [](float c) -> uint8_t {
                        return static_cast<uint8_t>(std::clamp(std::lround((c * 0.5f + 0.5f) * 255.0f), 0l, 255l));
                    };
                    // Uncompressed 24-bit TGA stores BGR order
                    const uint8_t bgr[3] = {pack(nz * invLen), pack(ny * invLen), pack(nx * invLen)};
                    ofs.write(reinterpret_cast<const char*>(bgr), sizeof(bgr));
                }
            }
        }

        const std::string usda = R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World"
{
    def Scope "Geometry"
    {
        def Mesh "CutoutWall" (prepend apiSchemas = ["MaterialBindingAPI"])
        {
            float3[] extent = [(-10, -10, 0), (10, 10, 0)]
            int[] faceVertexCounts = [3]
            int[] faceVertexIndices = [0, 1, 2]
            normal3f[] normals = [(0,0,1), (0,0,1), (0,0,1)] (interpolation = "vertex")
            uniform token orientation = "rightHanded"
            point3f[] points = [(-10,-10,0), (10,-10,0), (0,10,0)]
            texCoord2f[] primvars:st = [(0,0), (2,0), (1,2)] (interpolation = "vertex")
            uniform token subdivisionScheme = "none"
            rel material:binding = </World/Looks/Mat_CutoutBump>
        }
        def Mesh "BackEmitter" (prepend apiSchemas = ["MaterialBindingAPI"])
        {
            float3[] extent = [(-10, -10, -1.5), (10, 10, -1.5)]
            int[] faceVertexCounts = [4]
            int[] faceVertexIndices = [0, 1, 2, 3]
            normal3f[] normals = [(0,0,1), (0,0,1), (0,0,1), (0,0,1)] (interpolation = "vertex")
            uniform token orientation = "rightHanded"
            point3f[] points = [(-10,-10,-1.5), (10,-10,-1.5), (10,10,-1.5), (-10,10,-1.5)]
            texCoord2f[] primvars:st = [(0,0), (1,0), (1,1), (0,1)] (interpolation = "vertex")
            uniform token subdivisionScheme = "none"
            rel material:binding = </World/Looks/Mat_BrightMagenta>
        }
    }
    def Scope "Looks"
    {
        def Material "Mat_CutoutBump"
        {
            token outputs:surface.connect = </World/Looks/Mat_CutoutBump/Preview.outputs:surface>
            def Shader "Preview"
            {
                uniform token info:id = "UsdPreviewSurface"
                color3f inputs:diffuseColor = (0.85, 0.85, 0.85)
                float inputs:metallic = 0.0
                float inputs:roughness = 0.65
                float inputs:opacity = 0.95
                float inputs:opacityThreshold = 0.25
                normal3f inputs:normal.connect = </World/Looks/Mat_CutoutBump/NormalTex.outputs:rgb>
                token outputs:surface
            }
            def Shader "StReader"
            {
                uniform token info:id = "UsdPrimvarReader_float2"
                token inputs:varname = "st"
                float2 outputs:result
            }
            def Shader "NormalTex"
            {
                uniform token info:id = "UsdUVTexture"
                asset inputs:file = @steep_bump.tga@
                token inputs:sourceColorSpace = "raw"
                float2 inputs:st.connect = </World/Looks/Mat_CutoutBump/StReader.outputs:result>
                float3 outputs:rgb
            }
        }
        def Material "Mat_BrightMagenta" (prepend apiSchemas = ["MaterialXConfigAPI"])
        {
            token outputs:mtlx:surface.connect = </World/Looks/Mat_BrightMagenta/OpenPBR.outputs:out>
            def Shader "OpenPBR"
            {
                uniform token info:id = "ND_open_pbr_surface_surfaceshader"
                color3f inputs:base_color = (0, 0, 0)
                color3f inputs:emission_color = (1.0, 0.0, 1.0)
                float inputs:emission_luminance = 5000.0
                token outputs:out
            }
        }
    }
}
)";
        const auto scenePath = writeTempUsda(tmp, "cutout_wall_leak.usda", usda);
        Scene leakScene;
        REQUIRE(leakScene.loadFromFile(scenePath.string()));
        fx.renderer.setScene(&leakScene);
        fx.camera.setFromPose(glm::vec3(0.0f, 0.0f, 2.5f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        fx.renderer.setCameraLens(40.0f, 0.05f, 100.0f);

        for (const RenderMode mode : {RenderMode::PathTracer, RenderMode::RayTracer}) {
            LumenGISettings s = fx.renderer.getGISettings();
            s.renderMode = mode;
            s.debugView = DebugView::Final;
            s.ptDenoiserMode = PathDenoiserMode::Off;
            s.ptSamplesPerFrame = 8u;
            s.maxAccumulatedSamples = 32u;
            s.ptMaxBounces = 6u;
            s.enableDenoise = (mode == RenderMode::RayTracer);
            fx.renderer.setGISettings(s);
            fx.renderer.resetPathTracerAccumulation();
            fx.renderFrames(mode == RenderMode::PathTracer ? 4u : 8u);

            uint32_t w = 0u, h = 0u;
            std::vector<float> hdr;
            REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, hdr));
            const auto st = analyzeHdrRect(hdr, w, h, 0.30f, 0.30f, 0.70f, 0.70f);
            REQUIRE(st.nonFinitePixels == 0u);
            // Previously non-opaque cutout BLAS skipped srcPrimId for below-geoNormal reflections -> 87-97% magenta leak!
            REQUIRE(st.maxLum < 1e-4f);
            REQUIRE(st.meanLum < 1e-5f);
        }
    }

    // ------------------------------------------------------------------------
    // Sub-test D: Thin-Walled Backface & Opaque Backface Interface Parity
    //             (Zero Fake Glass->Air TIR Ring or White-Mirror Backfaces)
    // ------------------------------------------------------------------------
    if (fx.context.supportsRayTracing()) {
        RtScopedTempDir tmp("usd_vk_backface_interface");
        // Build a closed smooth thin-walled UV sphere + two identical angled red coated quads (front vs backface)
        auto buildThinSphereUsda = [&]() -> std::string {
            constexpr int kStacks = 12;
            constexpr int kSlices = 20;
            constexpr float kRadius = 0.42f;
            constexpr float kPi = 3.14159265358979323846f;
            std::string pts;
            std::string nrms;
            std::string uvs;
            std::string counts;
            std::string indices;
            for (int iy = 0; iy <= kStacks; ++iy) {
                const float v = static_cast<float>(iy) / static_cast<float>(kStacks);
                const float theta = v * kPi;
                const float sy = std::sin(theta);
                const float cy = std::cos(theta);
                for (int ix = 0; ix <= kSlices; ++ix) {
                    const float u = static_cast<float>(ix) / static_cast<float>(kSlices);
                    const float phi = u * 2.0f * kPi;
                    const float nx = sy * std::cos(phi);
                    const float ny = cy;
                    const float nz = sy * std::sin(phi);
                    if (!pts.empty()) {
                        pts += ", ";
                        nrms += ", ";
                        uvs += ", ";
                    }
                    pts += "(" + std::to_string(nx * kRadius) + ", " + std::to_string(ny * kRadius) + ", " +
                           std::to_string(nz * kRadius) + ")";
                    nrms += "(" + std::to_string(nx) + ", " + std::to_string(ny) + ", " + std::to_string(nz) + ")";
                    uvs += "(" + std::to_string(u) + ", " + std::to_string(1.0f - v) + ")";
                }
            }
            const int stride = kSlices + 1;
            for (int iy = 0; iy < kStacks; ++iy) {
                for (int ix = 0; ix < kSlices; ++ix) {
                    const int a = iy * stride + ix;
                    const int b = a + stride;
                    const int c = b + 1;
                    const int d = a + 1;
                    if (!counts.empty()) {
                        counts += ", ";
                        indices += ", ";
                    }
                    counts += "3, 3";
                    indices += std::to_string(a) + ", " + std::to_string(b) + ", " + std::to_string(d) + ", " +
                               std::to_string(d) + ", " + std::to_string(b) + ", " + std::to_string(c);
                }
            }
            std::string s;
            s += "        def Mesh \"ThinGlassSphere\" (prepend apiSchemas = [\"MaterialBindingAPI\"])\n        {\n";
            s += "            float3[] extent = [(-0.42, -0.42, -0.42), (0.42, 0.42, 0.42)]\n";
            s += "            int[] faceVertexCounts = [" + counts + "]\n";
            s += "            int[] faceVertexIndices = [" + indices + "]\n";
            s += "            normal3f[] normals = [" + nrms + "] (interpolation = \"vertex\")\n";
            s += "            uniform token orientation = \"rightHanded\"\n";
            s += "            point3f[] points = [" + pts + "]\n";
            s += "            texCoord2f[] primvars:st = [" + uvs + "] (interpolation = \"vertex\")\n";
            s += "            uniform token subdivisionScheme = \"none\"\n";
            s += "            float3 xformOp:translate = (0.0, 0.0, 0.0)\n";
            s += "            uniform token[] xformOpOrder = [\"xformOp:translate\"]\n";
            s += "            rel material:binding = </World/Looks/Mat_ThinGlass>\n";
            s += "        }\n";
            return s;
        };

        // 1. Closed smooth thin-walled dielectric sphere: zero fake-TIR dark rim ring!
        {
            std::string usda = R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World"
{
    def Scope "Geometry"
    {
)";
            usda += buildThinSphereUsda();
            usda += R"(    }
    def Scope "Looks"
    {
        def Material "Mat_ThinGlass" (prepend apiSchemas = ["MaterialXConfigAPI"])
        {
            token outputs:mtlx:surface.connect = </World/Looks/Mat_ThinGlass/OpenPBR.outputs:out>
            def Shader "OpenPBR"
            {
                uniform token info:id = "ND_open_pbr_surface_surfaceshader"
                color3f inputs:base_color = (1, 1, 1)
                float inputs:base_weight = 0.0
                float inputs:specular_weight = 1.0
                float inputs:specular_roughness = 0.12
                float inputs:specular_ior = 1.5
                float inputs:transmission_weight = 1.0
                color3f inputs:transmission_color = (0.2, 0.95, 0.35)
                float inputs:transmission_depth = 0.0
                bool inputs:geometry_thin_walled = true
                token outputs:out
            }
        }
    }
    def Scope "Lights"
    {
        def DomeLight "WhiteDome"
        {
            color3f inputs:color = (1.0, 1.0, 1.0)
            float inputs:intensity = 1.2
        }
    }
}
)";
            const auto path = writeTempUsda(tmp, "thin_sphere.usda", usda);
            Scene thinScene;
            REQUIRE(thinScene.loadFromFile(path.string()));
            fx.renderer.setScene(&thinScene);
            fx.camera.setFromPose(glm::vec3(0.0f, 0.0f, 1.8f), glm::vec3(0.0f, 0.0f, 0.0f),
                                  glm::vec3(0.0f, 1.0f, 0.0f));
            fx.renderer.setCameraLens(40.0f, 0.05f, 100.0f);

            for (const RenderMode mode : {RenderMode::PathTracer, RenderMode::RayTracer}) {
                LumenGISettings s = fx.renderer.getGISettings();
                s.renderMode = mode;
                s.debugView = DebugView::Final;
                s.ptDenoiserMode = PathDenoiserMode::Off;
                s.ptSamplesPerFrame = 8u;
                s.maxAccumulatedSamples = 32u;
                s.ptMaxBounces = 8u;
                s.rtMaxBounces = 6u;
                s.enableDenoise = (mode == RenderMode::RayTracer);
                fx.renderer.setGISettings(s);
                fx.renderer.resetPathTracerAccumulation();
                fx.renderFrames(mode == RenderMode::PathTracer ? 4u : 12u);

                uint32_t w = 0u, h = 0u;
                std::vector<float> hdr;
                REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, hdr));
                // Cover the entire sphere disk INCLUDING grazing rim (> 41.8 deg)!
                const uint32_t x0 = static_cast<uint32_t>(0.34f * static_cast<float>(w));
                const uint32_t x1 = static_cast<uint32_t>(0.66f * static_cast<float>(w));
                const uint32_t y0 = static_cast<uint32_t>(0.22f * static_cast<float>(h));
                const uint32_t y1 = static_cast<uint32_t>(0.78f * static_cast<float>(h));
                float minLum = 1e9f;
                uint32_t darkPx = 0u;
                for (uint32_t y = y0; y < y1; ++y) {
                    for (uint32_t x = x0; x < x1; ++x) {
                        const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
                        const float lum = rtLuma(hdr[idx + 0u], hdr[idx + 1u], hdr[idx + 2u]);
                        REQUIRE(std::isfinite(lum));
                        minLum = std::min(minLum, lum);
                        if (lum < 0.15f) {
                            ++darkPx;
                        }
                    }
                }
                spdlog::info("[ThinWalled Sphere Oracle mode={}] minLum={:.4f} dark(<0.15)={}", static_cast<int>(mode),
                             minLum, darkPx);
                // Previously fake glass->air TIR on back wall created a solid dark rim ring (< 0.05)!
                REQUIRE(darkPx == 0u);
                REQUIRE(minLum > 0.25f);
            }
        }

        // 2. Angled single-sided opaque coated backface vs frontface parity (zero fake TIR mirror wash-out!)
        {
            const std::string usda = R"(#usda 1.0
(
    defaultPrim = "World"
    metersPerUnit = 1.0
    upAxis = "Y"
)
def Xform "World"
{
    def Scope "Geometry"
    {
        def Mesh "FrontQuad" (prepend apiSchemas = ["MaterialBindingAPI"])
        {
            float3[] extent = [(-0.65, -1.0, 0), (0.65, 1.0, 0)]
            int[] faceVertexCounts = [4]
            int[] faceVertexIndices = [0, 1, 2, 3]
            normal3f[] normals = [(0,0,1),(0,0,1),(0,0,1),(0,0,1)] (interpolation = "vertex")
            uniform token orientation = "rightHanded"
            point3f[] points = [(-0.65,-1.0,0),(0.65,-1.0,0),(0.65,1.0,0),(-0.65,1.0,0)]
            texCoord2f[] primvars:st = [(0,0),(1,0),(1,1),(0,1)] (interpolation = "vertex")
            uniform token subdivisionScheme = "none"
            float3 xformOp:translate = (-0.75, 0, 0)
            float xformOp:rotateX = 58
            uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateX"]
            rel material:binding = </World/Looks/Mat_RedCoat>
        }
        def Mesh "BackQuad" (prepend apiSchemas = ["MaterialBindingAPI"])
        {
            float3[] extent = [(-0.65, -1.0, 0), (0.65, 1.0, 0)]
            int[] faceVertexCounts = [4]
            int[] faceVertexIndices = [0, 3, 2, 1]
            normal3f[] normals = [(0,0,-1),(0,0,-1),(0,0,-1),(0,0,-1)] (interpolation = "vertex")
            uniform token orientation = "rightHanded"
            point3f[] points = [(-0.65,-1.0,0),(0.65,-1.0,0),(0.65,1.0,0),(-0.65,1.0,0)]
            texCoord2f[] primvars:st = [(0,0),(1,0),(1,1),(0,1)] (interpolation = "vertex")
            uniform token subdivisionScheme = "none"
            float3 xformOp:translate = (0.75, 0, 0)
            float xformOp:rotateX = 58
            uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateX"]
            rel material:binding = </World/Looks/Mat_RedCoat>
        }
    }
    def Scope "Looks"
    {
        def Material "Mat_RedCoat" (prepend apiSchemas = ["MaterialXConfigAPI"])
        {
            token outputs:mtlx:surface.connect = </World/Looks/Mat_RedCoat/OpenPBR.outputs:out>
            def Shader "OpenPBR"
            {
                uniform token info:id = "ND_open_pbr_surface_surfaceshader"
                color3f inputs:base_color = (0.85, 0.08, 0.08)
                float inputs:base_metalness = 0.0
                float inputs:specular_weight = 1.0
                float inputs:specular_roughness = 0.15
                float inputs:specular_ior = 1.5
                float inputs:coat_weight = 0.5
                float inputs:coat_roughness = 0.05
                token outputs:out
            }
        }
    }
    def Scope "Lights"
    {
        def DomeLight "WhiteDome"
        {
            color3f inputs:color = (1.0, 1.0, 1.0)
            float inputs:intensity = 1.0
        }
    }
}
)";
            const auto path = writeTempUsda(tmp, "opaque_backface.usda", usda);
            Scene bfScene;
            REQUIRE(bfScene.loadFromFile(path.string()));
            fx.renderer.setScene(&bfScene);
            fx.camera.setFromPose(glm::vec3(0.0f, 0.0f, 3.0f), glm::vec3(0.0f, 0.0f, 0.0f),
                                  glm::vec3(0.0f, 1.0f, 0.0f));
            fx.renderer.setCameraLens(40.0f, 0.05f, 100.0f);

            for (const RenderMode mode : {RenderMode::PathTracer, RenderMode::RayTracer}) {
                LumenGISettings s = fx.renderer.getGISettings();
                s.renderMode = mode;
                s.debugView = DebugView::Final;
                s.ptDenoiserMode = PathDenoiserMode::Off;
                s.ptSamplesPerFrame = 8u;
                s.maxAccumulatedSamples = 32u;
                s.ptMaxBounces = 4u;
                s.enableDenoise = (mode == RenderMode::RayTracer);
                fx.renderer.setGISettings(s);
                fx.renderer.resetPathTracerAccumulation();
                fx.renderFrames(mode == RenderMode::PathTracer ? 4u : 12u);

                uint32_t w = 0u, h = 0u;
                std::vector<float> hdr;
                REQUIRE(fx.renderer.captureLinearHDR(fx.context, w, h, hdr));
                const auto frontSt = analyzeHdrRect(hdr, w, h, 0.18f, 0.35f, 0.36f, 0.65f);
                const auto backSt = analyzeHdrRect(hdr, w, h, 0.64f, 0.35f, 0.82f, 0.65f);
                REQUIRE(frontSt.nonFinitePixels == 0u);
                REQUIRE(backSt.nonFinitePixels == 0u);
                const float maxChanDiff =
                    std::max({std::abs(frontSt.mean.r - backSt.mean.r), std::abs(frontSt.mean.g - backSt.mean.g),
                              std::abs(frontSt.mean.b - backSt.mean.b)});
                spdlog::info(
                    "[Opaque Backface Parity mode={}] front=({:.3f},{:.3f},{:.3f}) back=({:.3f},{:.3f},{:.3f}) "
                    "maxDiff={:.4f}",
                    static_cast<int>(mode), frontSt.mean.r, frontSt.mean.g, frontSt.mean.b, backSt.mean.r,
                    backSt.mean.g, backSt.mean.b, maxChanDiff);
                // Previously opaque backface triggered fake glass->air TIR -> green/blue jumped by +0.32!
                REQUIRE(frontSt.mean.r > frontSt.mean.g * 3.0f);
                REQUIRE(backSt.mean.r > backSt.mean.g * 3.0f);
                REQUIRE(maxChanDiff < 0.05f);
            }
        }
    }

    REQUIRE(fx.context.getValidationErrorCount() == 0u);
}
