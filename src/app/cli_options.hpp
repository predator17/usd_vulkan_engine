#pragma once

#include "render/gi/gi_types.hpp"
#include "render/gi/temporal_upscaler.hpp"
#include "render/vulkan_swapchain.hpp"
#include "scene/scene.hpp"

#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <string>

namespace usd_vk {

/**
 * @brief Explicit initial visibility for floating Dear ImGui panels (--ui-panels).
 */
struct UiPanelVisibility {
    bool customized = false;
    bool stats = true;
    bool gi = false;
    bool outliner = false;
    bool skeleton = false;
    bool profiler = false;
};

/**
 * @brief Parsed command-line options for the USD Vulkan Engine executable.
 */
struct CliOptions {
    std::string assetPath;
    int width = 1280;
    int height = 720;
    uint64_t maxFrames = 0;
    bool framesExplicitlySet = false;
    bool enableValidation = true;
    bool headless = false;
    bool forceDisableRT = false;
    bool pauseAnimation = false;
    bool gpuSkinning = false;
    bool disableGpuCulling = false;
    bool mtlxLiveShaders = false;
    bool asyncCompute = false;
    bool mtRecording = false;
    bool shaderHotReload = false;
    int cameraIndex = 0;
    std::string cameraName;
    float exposure = 1.0f;
    double startFrame = -1.0;
    bool hasStartFrame = false;
    SceneLoadOptions sceneLoadOptions{};
    uint32_t maxTextureDimension = 0u; // 0 = TextureManager default
    uint64_t vramBudgetMB = 0u;        // 0 = auto min(3.5 GiB, 35% VRAM)
    bool convertExrAcesCgToLinearSrgb = false;
    UpscalerConfig upscalerConfig{UpscalerBackend::None, 1.0f, 0.25f, true};
    RenderMode renderMode = RenderMode::LumenGI;
    DebugView debugView = DebugView::Final;
    TonemapMode tonemapMode = TonemapMode::ACES;
    PathDenoiserMode ptDenoiserMode = PathDenoiserMode::SvgfAtrous;
    uint32_t ptSamplesPerFrame = 1u;
    uint32_t maxAccumulatedSamples = 256u;
    bool maxAccumulatedSamplesExplicitlySet = false;
    uint32_t ptMaxBounces = 8u;
    uint32_t rtMaxBounces = 4u;
    uint32_t rtAoSamples = 2u;
    PresentModePreference presentMode = PresentModePreference::Auto;
    std::filesystem::path screenshotPath;
    std::filesystem::path screenshotUiPath;
    std::filesystem::path exrOutPath;
    UiPanelVisibility uiPanels{};
    std::string selectPrimPath;
    bool showHelp = false;
};

/**
 * @brief Parse command-line arguments into CliOptions.
 * @param argc Argument count (including argv[0]).
 * @param argv Argument vector.
 * @param opts Output options structure (reset/populated by parser).
 * @param outError Optional error message populated on failure; when null, errors print to std::cerr.
 * @return true if arguments were parsed cleanly, false on invalid or incomplete flags.
 */
bool parseCommandLineArgs(int argc, const char* const* argv, CliOptions& opts, std::string* outError = nullptr);

bool parseCommandLineArgs(int argc, char* argv[], CliOptions& opts, std::string* outError = nullptr);

/**
 * @brief Print formatted CLI usage documentation to an output stream.
 */
void printCliUsage(const char* programName, std::ostream& out);

/**
 * @brief Resolve a requested or default USD/MaterialX asset path relative to CWD or executable ancestors.
 */
std::string resolveAssetPath(const std::string& requestedPath, const char* argv0);

} // namespace usd_vk
