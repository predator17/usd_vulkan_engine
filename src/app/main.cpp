#include "application.hpp"
#include "cli_options.hpp"
#include "core/logger.hpp"

#include <spdlog/spdlog.h>

#include <csignal>
#include <iostream>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// Request the discrete high-performance GPU on hybrid/Optimus Windows laptops
// (including DXGI/WSI swapchain presentation handoff over Remote Desktop).
extern "C" {
__declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

namespace {

volatile std::sig_atomic_t g_receivedSignal = 0;

// Strictly async-signal-safe: touches only sig_atomic_t and a lock-free std::atomic<bool>.
void signalHandler(int sig) noexcept {
    g_receivedSignal = sig;
    usd_vk::Application::requestGlobalShutdown();
}

#if defined(_WIN32)
BOOL WINAPI win32ConsoleCtrlHandler(DWORD ctrlType) {
    switch (ctrlType) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        g_receivedSignal = static_cast<std::sig_atomic_t>(SIGINT);
        usd_vk::Application::requestGlobalShutdown();
        return TRUE;
    default: return FALSE;
    }
}
#endif

struct LoggerScopeGuard {
    LoggerScopeGuard() { usd_vk::Logger::init(); }
    ~LoggerScopeGuard() { usd_vk::Logger::shutdown(); }
};

} // namespace

int main(int argc, char* argv[]) {
    const char* programName = (argc > 0 && argv && argv[0] && argv[0][0] != '\0') ? argv[0] : "usd_vulkan_engine";

    usd_vk::CliOptions opts;
    if (!usd_vk::parseCommandLineArgs(argc, argv, opts)) {
        usd_vk::printCliUsage(programName, std::cerr);
        return 1;
    }
    if (opts.showHelp) {
        usd_vk::printCliUsage(programName, std::cout);
        return 0;
    }

    LoggerScopeGuard loggerGuard;
    SPDLOG_INFO("USD Vulkan Engine starting...");

    usd_vk::Application::clearGlobalShutdown();
    g_receivedSignal = 0;

    std::signal(SIGINT, signalHandler);
#ifdef SIGTERM
    std::signal(SIGTERM, signalHandler);
#endif
#if defined(_WIN32)
    SetConsoleCtrlHandler(win32ConsoleCtrlHandler, TRUE);
#endif

    const std::string usdFile = usd_vk::resolveAssetPath(opts.assetPath, programName);

    usd_vk::Application app;
    app.setMaxFrames(opts.maxFrames);
    app.setPreferredPresentMode(opts.presentMode);
    {
        usd_vk::LumenGISettings giSettings = app.getGISettings();
        giSettings.renderMode = opts.renderMode;
        giSettings.debugView = opts.debugView;
        giSettings.tonemapMode = opts.tonemapMode;
        giSettings.forceDisableRT = opts.forceDisableRT;
        giSettings.exposure = opts.exposure;
        giSettings.ptDenoiserMode = opts.ptDenoiserMode;
        giSettings.ptSamplesPerFrame = opts.ptSamplesPerFrame;
        giSettings.maxAccumulatedSamples = opts.maxAccumulatedSamples;
        giSettings.ptMaxBounces = opts.ptMaxBounces;
        giSettings.rtMaxBounces = opts.rtMaxBounces;
        giSettings.rtAoSamples = opts.rtAoSamples;
        app.setGISettings(giSettings);
    }
    app.setUpscalerConfig(opts.upscalerConfig);
    app.setGpuSkinningEnabled(opts.gpuSkinning);
    if (opts.disableGpuCulling) {
        app.setGpuCullingEnabled(false);
    }
    app.setMaterialXLiveShadersEnabled(opts.mtlxLiveShaders);
    app.setAsyncComputeEnabled(opts.asyncCompute);
    app.setMultithreadedRecording(opts.mtRecording);
    app.setShaderHotReloadEnabled(opts.shaderHotReload);
    app.setSceneLoadOptions(opts.sceneLoadOptions);
    if (opts.maxTextureDimension > 0u) {
        app.setMaxTextureDimension(opts.maxTextureDimension);
    }
    if (opts.vramBudgetMB > 0u) {
        app.setTextureVramBudgetBytes(opts.vramBudgetMB * 1024ull * 1024ull);
    }
    app.setConvertExrAcesCgToLinearSrgb(opts.convertExrAcesCgToLinearSrgb);
    if (!opts.cameraName.empty()) {
        app.setRequestedCameraName(opts.cameraName);
    } else {
        app.setRequestedCameraIndex(opts.cameraIndex);
    }
    if (!opts.screenshotPath.empty()) {
        app.setScreenshotPath(opts.screenshotPath);
    }
    if (!opts.screenshotUiPath.empty()) {
        app.setScreenshotUiPath(opts.screenshotUiPath);
    }
    if (!opts.exrOutPath.empty()) {
        app.setExrOutputPath(opts.exrOutPath);
    }
    if (opts.uiPanels.customized) {
        app.setInitialUiPanels(opts.uiPanels.stats, opts.uiPanels.gi, opts.uiPanels.outliner, opts.uiPanels.skeleton,
                               opts.uiPanels.profiler);
    }
    if (!opts.selectPrimPath.empty()) {
        app.setSelectedPrimPath(opts.selectPrimPath);
    }

    if (!app.initialize("USD Vulkan Engine", opts.width, opts.height, opts.enableValidation, opts.headless)) {
        SPDLOG_ERROR("Failed to initialize application");
        return 1;
    }

    const bool sceneLoaded = app.loadScene(usdFile);
    if (!sceneLoaded) {
        if (!opts.assetPath.empty() || opts.headless) {
            SPDLOG_ERROR("Failed to load requested USD file: {}", usdFile);
            app.shutdown();
            return 1;
        }
        SPDLOG_WARN("Failed to load USD file: {}", usdFile);
        SPDLOG_INFO("Usage: {} [options] <path/to/file.usda>", programName);
    }

    if (opts.hasStartFrame && !sceneLoaded) {
        app.seekFrame(opts.startFrame);
        if (!opts.pauseAnimation) {
            app.setPlaying(true);
        }
    } else if (opts.pauseAnimation) {
        app.setPlaying(false);
    }

    SPDLOG_INFO("Starting render loop...");
    app.run();

    if (g_receivedSignal != 0) {
        SPDLOG_INFO("Shutdown triggered by signal {}", static_cast<int>(g_receivedSignal));
    }

    const bool deviceLost = app.wasDeviceLost();
    SPDLOG_INFO("Shutting down...");
    app.shutdown();

    return deviceLost ? 2 : 0;
}
