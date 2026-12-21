#include "application.hpp"
#include "core/logger.hpp"

#include <spdlog/spdlog.h>

#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

volatile std::sig_atomic_t g_receivedSignal = 0;

// Strictly async-signal-safe: touches only sig_atomic_t and a lock-free std::atomic<bool>.
void signalHandler(int sig) noexcept {
    g_receivedSignal = sig;
    Application::requestGlobalShutdown();
}

struct LoggerScopeGuard {
    LoggerScopeGuard() { usd_vk::Logger::init(); }
    ~LoggerScopeGuard() { usd_vk::Logger::shutdown(); }
};

struct CliOptions {
    std::string assetPath;
    int width = 1280;
    int height = 720;
    uint64_t maxFrames = 0;
    bool enableValidation = true;
    bool headless = false;
    bool wireframe = false;
    bool showHelp = false;
};

void printUsage(const char* programName) {
    std::cout
        << "Usage: " << programName << " [options] [path/to/scene.usda]\n\n"
        << "Options:\n"
        << "  -h, --help            Show this help message and exit\n"
        << "  --width <pixels>      Initial window width (default: 1280)\n"
        << "  --height <pixels>     Initial window height (default: 720)\n"
        << "  --headless            Create a hidden window for automated/headless runs\n"
        << "  --frames <N>          Exit cleanly after rendering N frames (0 = unlimited)\n"
        << "  --no-validation       Disable Vulkan validation layers\n"
        << "  --wireframe           Start in wireframe display mode\n";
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
        } else if (arg == "--wireframe") {
            opts.wireframe = true;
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
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "Unknown option: " << arg << "\n";
            return false;
        } else {
            opts.assetPath = std::string(arg);
        }
    }
    return true;
}

std::filesystem::path getExecutableDirectory(const char* argv0) {
    std::error_code ec;
    const auto selfExe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !selfExe.empty()) {
        return selfExe.parent_path();
    }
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

    // Default asset search order relative to CWD / executable / repo root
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

    Application::clearGlobalShutdown();
    g_receivedSignal = 0;

    std::signal(SIGINT, signalHandler);
    std::signal(SIGTERM, signalHandler);

    const std::string usdFile = resolveAssetPath(opts.assetPath, argv[0]);

    Application app;
    app.setMaxFrames(opts.maxFrames);

    if (!app.initialize("USD Vulkan Engine",
                        opts.width,
                        opts.height,
                        opts.enableValidation,
                        opts.headless)) {
        SPDLOG_ERROR("Failed to initialize application");
        return 1;
    }

    if (opts.wireframe) {
        app.setWireframeMode(true);
    }

    if (!app.loadScene(usdFile)) {
        SPDLOG_WARN("Failed to load USD file: {}", usdFile);
        SPDLOG_INFO("Usage: {} [options] <path/to/file.usda>", argv[0]);
    }

    SPDLOG_INFO("Starting render loop...");
    SPDLOG_INFO("Controls:");
    SPDLOG_INFO("  ESC      - Exit");
    SPDLOG_INFO("  Ctrl+O   - Open USD / MaterialX file");
    SPDLOG_INFO("  SPACE    - Pause/Play animation");
    SPDLOG_INFO("  LEFT     - Previous frame");
    SPDLOG_INFO("  RIGHT    - Next frame");

    app.run();

    if (g_receivedSignal != 0) {
        SPDLOG_INFO("Shutdown triggered by signal {}", static_cast<int>(g_receivedSignal));
    }

    SPDLOG_INFO("Shutting down...");
    app.shutdown();

    return 0;
}
