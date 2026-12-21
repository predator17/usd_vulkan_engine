#include "application.hpp"
#include "core/logger.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#elif defined(__APPLE__)
#  include <mach-o/dyld.h>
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
        default:
            return FALSE;
    }
}
#endif

struct LoggerScopeGuard {
    LoggerScopeGuard() { usd_vk::Logger::init(); }
    ~LoggerScopeGuard() { usd_vk::Logger::shutdown(); }
};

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
    float exposure = 1.0f;
    float startFrame = -1.0f;
    usd_vk::UpscalerConfig upscalerConfig{usd_vk::UpscalerBackend::None, 1.0f, 0.25f, true};
    usd_vk::RenderMode renderMode = usd_vk::RenderMode::LumenGI;
    usd_vk::DebugView debugView = usd_vk::DebugView::Final;
    usd_vk::TonemapMode tonemapMode = usd_vk::TonemapMode::ACES;
    std::filesystem::path screenshotPath;
    std::filesystem::path exrOutPath;
    bool showHelp = false;
};

void printUsage(const char* programName) {
    std::cout
        << "Usage: " << programName << " [options] [path/to/scene.usda]\n\n"
        << "Options:\n"
        << "  -h, --help                Show this help message and exit\n"
        << "  --width <pixels>          Initial window width (default: 1280)\n"
        << "  --height <pixels>         Initial window height (default: 720)\n"
        << "  --headless                Create a hidden window for automated/headless runs\n"
        << "  --frames <N>              Exit cleanly after rendering N frames (0 = unlimited)\n"
        << "  --no-validation           Disable Vulkan validation layers\n"
        << "  --render-mode <mode>      lumen (default), openpbr, solid, wireframe\n"
        << "  --debug-view <view>       final, albedo, normals, roughness_metallic, direct,\n"
        << "                            indirect, reflections, surface_cache, motion\n"
        << "  --tonemap <mode>          aces (default), agx, none\n"
        << "  --no-rt                   Force-disable hardware ray tracing (run fallback GI)\n"
        << "  --upscaler <backend>      none (default), taau (built-in TAAU + RCAS)\n"
        << "  --upscale-scale <float>   Internal render scale in [0.5, 1.0] (e.g. 0.67)\n"
        << "  --gpu-skinning            Enable GPU compute skeletal skinning + in-place BLAS refit\n"
        << "  --no-gpu-culling          Disable GPU frustum culling & indirect multi-draw\n"
        << "  --mtlx-live-shaders       Enable live compiled MaterialX G-Buffer pipelines\n"
        << "  --async-compute           Enable dedicated async compute queue timeline sync\n"
        << "  --mt-recording            Enable multi-threaded secondary command buffer recording\n"
        << "  --shader-hot-reload       Enable live GLSL shader hot-reload file watcher\n"
        << "  --camera <index>          Select authored UsdGeomCamera by 0-based index\n"
        << "  --exposure <value>        Linear exposure multiplier (default: 1.0)\n"
        << "  --start-frame <frame>     Seek to animation frame on startup\n"
        << "  --pause                   Start with animation paused\n"
        << "  --screenshot <out.png>    Save tonemapped PNG screenshot after final frame\n"
        << "  --exr-out <out.exr>       Save linear HDR EXR capture after final frame\n"
        << "  --wireframe               Shortcut for --render-mode wireframe\n";
}

std::string toLowerCopy(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

bool parsePositiveInt(const char* arg, int& outValue) {
    if (!arg || *arg == '\0') {
        return false;
    }
    char* end = nullptr;
    const long val = std::strtol(arg, &end, 10);
    if (end == arg || *end != '\0' || val <= 0 || val > 16384) {
        return false;
    }
    outValue = static_cast<int>(val);
    return true;
}

bool parseNonNegativeInt(const char* arg, int& outValue) {
    if (!arg || *arg == '\0') {
        return false;
    }
    char* end = nullptr;
    const long val = std::strtol(arg, &end, 10);
    if (end == arg || *end != '\0' || val < 0 || val > 100000) {
        return false;
    }
    outValue = static_cast<int>(val);
    return true;
}

bool parseNonNegativeUint64(const char* arg, uint64_t& outValue) {
    if (!arg || *arg == '\0') {
        return false;
    }
    char* end = nullptr;
    const unsigned long long val = std::strtoull(arg, &end, 10);
    if (end == arg || *end != '\0') {
        return false;
    }
    outValue = static_cast<uint64_t>(val);
    return true;
}

bool parseFloat(const char* arg, float& outValue) {
    if (!arg || *arg == '\0') {
        return false;
    }
    char* end = nullptr;
    const float val = std::strtof(arg, &end);
    if (end == arg || *end != '\0') {
        return false;
    }
    outValue = val;
    return true;
}

bool parseRenderMode(std::string_view raw, usd_vk::RenderMode& out) {
    const std::string s = toLowerCopy(raw);
    if (s == "lumen" || s == "lumengi" || s == "lumen_gi" || s == "lumen-gi" || s == "hybrid" || s == "hybridgi") {
        out = usd_vk::RenderMode::LumenGI;
        return true;
    }
    if (s == "openpbr" || s == "pbr") {
        out = usd_vk::RenderMode::OpenPBR;
        return true;
    }
    if (s == "solid") {
        out = usd_vk::RenderMode::Solid;
        return true;
    }
    if (s == "wireframe" || s == "wire") {
        out = usd_vk::RenderMode::Wireframe;
        return true;
    }
    return false;
}

bool parseDebugView(std::string_view raw, usd_vk::DebugView& out) {
    const std::string s = toLowerCopy(raw);
    if (s == "final") { out = usd_vk::DebugView::Final; return true; }
    if (s == "albedo" || s == "basecolor") { out = usd_vk::DebugView::Albedo; return true; }
    if (s == "normal" || s == "normals") { out = usd_vk::DebugView::Normals; return true; }
    if (s == "roughness_metallic" || s == "roughness" || s == "metallic" || s == "rm") {
        out = usd_vk::DebugView::RoughnessMetallic;
        return true;
    }
    if (s == "direct" || s == "direct_lighting" || s == "directlighting") {
        out = usd_vk::DebugView::DirectLighting;
        return true;
    }
    if (s == "indirect" || s == "indirect_gi" || s == "indirectgi" || s == "gi") {
        out = usd_vk::DebugView::IndirectGI;
        return true;
    }
    if (s == "reflections" || s == "reflection" || s == "specular") {
        out = usd_vk::DebugView::Reflections;
        return true;
    }
    if (s == "surface_cache" || s == "surfacecache" || s == "cache") {
        out = usd_vk::DebugView::SurfaceCache;
        return true;
    }
    if (s == "motion" || s == "motion_vectors" || s == "motionvectors") {
        out = usd_vk::DebugView::MotionVectors;
        return true;
    }
    return false;
}

bool parseTonemapMode(std::string_view raw, usd_vk::TonemapMode& out) {
    const std::string s = toLowerCopy(raw);
    if (s == "aces") { out = usd_vk::TonemapMode::ACES; return true; }
    if (s == "agx") { out = usd_vk::TonemapMode::AgX; return true; }
    if (s == "none" || s == "linear") { out = usd_vk::TonemapMode::None; return true; }
    return false;
}

bool parseUpscalerBackend(std::string_view raw, usd_vk::UpscalerBackend& out) {
    const std::string s = toLowerCopy(raw);
    if (s == "none" || s == "off") { out = usd_vk::UpscalerBackend::None; return true; }
    if (s == "taau" || s == "builtin" || s == "builtintaau") { out = usd_vk::UpscalerBackend::BuiltinTAAU; return true; }
    if (s == "dlss") { out = usd_vk::UpscalerBackend::DLSS; return true; }
    if (s == "fsr") { out = usd_vk::UpscalerBackend::FSR; return true; }
    if (s == "xess") { out = usd_vk::UpscalerBackend::XeSS; return true; }
    return false;
}

bool parseCliArgs(int argc, char* argv[], CliOptions& opts) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "-h" || arg == "--help") {
            opts.showHelp = true;
            return true;
        } else if (arg == "--headless") {
            opts.headless = true;
        } else if (arg == "--no-validation") {
            opts.enableValidation = false;
        } else if (arg == "--no-rt") {
            opts.forceDisableRT = true;
        } else if (arg == "--pause") {
            opts.pauseAnimation = true;
        } else if (arg == "--wireframe") {
            opts.renderMode = usd_vk::RenderMode::Wireframe;
        } else if (arg == "--gpu-skinning") {
            opts.gpuSkinning = true;
        } else if (arg == "--no-gpu-culling") {
            opts.disableGpuCulling = true;
        } else if (arg == "--mtlx-live-shaders") {
            opts.mtlxLiveShaders = true;
        } else if (arg == "--async-compute") {
            opts.asyncCompute = true;
        } else if (arg == "--mt-recording") {
            opts.mtRecording = true;
        } else if (arg == "--shader-hot-reload") {
            opts.shaderHotReload = true;
        } else if (arg == "--upscaler" && i + 1 < argc) {
            if (!parseUpscalerBackend(argv[++i], opts.upscalerConfig.backend)) {
                std::cerr << "Invalid --upscaler value (expected: none, taau)\n";
                return false;
            }
        } else if (arg == "--upscale-scale" && i + 1 < argc) {
            float scale = 1.0f;
            if (!parseFloat(argv[++i], scale) || scale < 0.5f || scale > 1.0f) {
                std::cerr << "Invalid --upscale-scale value (expected float in [0.5, 1.0])\n";
                return false;
            }
            opts.upscalerConfig.renderScale = scale;
        } else if (arg == "--width" && i + 1 < argc) {
            if (!parsePositiveInt(argv[++i], opts.width)) {
                std::cerr << "Invalid --width value\n";
                return false;
            }
        } else if (arg == "--height" && i + 1 < argc) {
            if (!parsePositiveInt(argv[++i], opts.height)) {
                std::cerr << "Invalid --height value\n";
                return false;
            }
        } else if ((arg == "--frames" || arg == "--max-frames") && i + 1 < argc) {
            if (!parseNonNegativeUint64(argv[++i], opts.maxFrames)) {
                std::cerr << "Invalid --frames value\n";
                return false;
            }
            opts.framesExplicitlySet = true;
        } else if (arg == "--render-mode" && i + 1 < argc) {
            if (!parseRenderMode(argv[++i], opts.renderMode)) {
                std::cerr << "Invalid --render-mode value\n";
                return false;
            }
        } else if (arg == "--debug-view" && i + 1 < argc) {
            if (!parseDebugView(argv[++i], opts.debugView)) {
                std::cerr << "Invalid --debug-view value\n";
                return false;
            }
        } else if (arg == "--tonemap" && i + 1 < argc) {
            if (!parseTonemapMode(argv[++i], opts.tonemapMode)) {
                std::cerr << "Invalid --tonemap value\n";
                return false;
            }
        } else if (arg == "--camera" && i + 1 < argc) {
            if (!parseNonNegativeInt(argv[++i], opts.cameraIndex)) {
                std::cerr << "Invalid --camera value\n";
                return false;
            }
        } else if (arg == "--exposure" && i + 1 < argc) {
            if (!parseFloat(argv[++i], opts.exposure) || opts.exposure <= 0.0f) {
                std::cerr << "Invalid --exposure value\n";
                return false;
            }
        } else if (arg == "--start-frame" && i + 1 < argc) {
            if (!parseFloat(argv[++i], opts.startFrame)) {
                std::cerr << "Invalid --start-frame value\n";
                return false;
            }
        } else if (arg == "--screenshot" && i + 1 < argc) {
            opts.screenshotPath = argv[++i];
        } else if (arg == "--exr-out" && i + 1 < argc) {
            opts.exrOutPath = argv[++i];
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "Unknown or incomplete option: " << arg << "\n";
            return false;
        } else {
            opts.assetPath = std::string(arg);
        }
    }

    if (opts.headless && !opts.framesExplicitlySet &&
        (!opts.screenshotPath.empty() || !opts.exrOutPath.empty())) {
        opts.maxFrames = 24;
    }

    return true;
}

std::filesystem::path getExecutableDirectory(const char* argv0) {
    std::error_code ec;
#if defined(_WIN32)
    std::vector<char> buf(MAX_PATH, '\0');
    DWORD len = GetModuleFileNameA(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    while (len > 0 && len == buf.size() && buf.size() < 32768) {
        buf.resize(buf.size() * 2, '\0');
        len = GetModuleFileNameA(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    }
    if (len > 0 && len < buf.size()) {
        return std::filesystem::path(std::string(buf.data(), len)).parent_path();
    }
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size > 0) {
        std::string buf(size, '\0');
        if (_NSGetExecutablePath(buf.data(), &size) == 0) {
            const auto canonical = std::filesystem::weakly_canonical(std::filesystem::path(buf.c_str()), ec);
            return (ec ? std::filesystem::path(buf.c_str()) : canonical).parent_path();
        }
    }
#elif defined(__linux__)
    const auto selfExe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !selfExe.empty()) {
        return selfExe.parent_path();
    }
#endif
    if (argv0 && *argv0 != '\0') {
        const auto exePath = std::filesystem::weakly_canonical(argv0, ec);
        if (!ec && !exePath.empty()) {
            return exePath.parent_path();
        }
    }
    return std::filesystem::current_path(ec);
}

std::vector<std::filesystem::path> buildSearchRoots(const char* argv0) {
    std::vector<std::filesystem::path> roots;
    std::error_code ec;

    const auto cwd = std::filesystem::current_path(ec);
    if (!ec && !cwd.empty()) {
        roots.push_back(cwd);
    }

    auto dir = getExecutableDirectory(argv0);
    for (int depth = 0; depth < 5 && !dir.empty(); ++depth) {
        roots.push_back(dir);
        const auto parent = dir.parent_path();
        if (parent == dir) {
            break;
        }
        dir = parent;
    }

    return roots;
}

std::string resolveAssetPath(const std::string& requestedPath, const char* argv0) {
    std::error_code ec;
    const auto roots = buildSearchRoots(argv0);

    if (!requestedPath.empty()) {
        const std::filesystem::path req(requestedPath);
        if (std::filesystem::exists(req, ec)) {
            return req.string();
        }
        if (req.is_relative()) {
            for (const auto& root : roots) {
                const auto candidate = root / req;
                if (std::filesystem::exists(candidate, ec)) {
                    return candidate.string();
                }
            }
        }
        return requestedPath;
    }

    const std::vector<std::filesystem::path> defaults = {
        std::filesystem::path("data") / "scenes" / "01_cornell_box_gi.usda",
        std::filesystem::path("data") / "spinning_cube.usda",
    };

    for (const auto& rel : defaults) {
        for (const auto& root : roots) {
            const auto candidate = root / rel;
            if (std::filesystem::exists(candidate, ec)) {
                return candidate.string();
            }
        }
    }

    return (std::filesystem::path("data") / "spinning_cube.usda").string();
}

} // namespace

int main(int argc, char* argv[]) {
    CliOptions opts;
    if (!parseCliArgs(argc, argv, opts)) {
        printUsage(argv[0]);
        return 1;
    }
    if (opts.showHelp) {
        printUsage(argv[0]);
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

    const std::string usdFile = resolveAssetPath(opts.assetPath, argv[0]);

    usd_vk::Application app;
    app.setMaxFrames(opts.maxFrames);
    app.setRenderMode(opts.renderMode);
    app.setDebugView(opts.debugView);
    app.setTonemapMode(opts.tonemapMode);
    app.setForceDisableRT(opts.forceDisableRT);
    app.setExposure(opts.exposure);
    app.setUpscalerConfig(opts.upscalerConfig);
    app.setGpuSkinningEnabled(opts.gpuSkinning);
    if (opts.disableGpuCulling) {
        app.setGpuCullingEnabled(false);
    }
    app.setMaterialXLiveShadersEnabled(opts.mtlxLiveShaders);
    app.setAsyncComputeEnabled(opts.asyncCompute);
    app.setMultithreadedRecording(opts.mtRecording);
    app.setShaderHotReloadEnabled(opts.shaderHotReload);
    app.setRequestedCameraIndex(opts.cameraIndex);
    if (!opts.screenshotPath.empty()) {
        app.setScreenshotPath(opts.screenshotPath);
    }
    if (!opts.exrOutPath.empty()) {
        app.setExrOutputPath(opts.exrOutPath);
    }

    if (!app.initialize("USD Vulkan Engine",
                        opts.width,
                        opts.height,
                        opts.enableValidation,
                        opts.headless)) {
        SPDLOG_ERROR("Failed to initialize application");
        return 1;
    }

    if (!app.loadScene(usdFile)) {
        SPDLOG_WARN("Failed to load USD file: {}", usdFile);
        SPDLOG_INFO("Usage: {} [options] <path/to/file.usda>", argv[0]);
    }

    if (opts.startFrame >= 0.0f) {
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

    SPDLOG_INFO("Shutting down...");
    app.shutdown();

    return 0;
}
