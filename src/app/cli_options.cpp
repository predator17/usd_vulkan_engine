#include "cli_options.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <ranges>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace usd_vk {

namespace {

std::string toLowerCopy(std::string_view sv) {
    std::string out(sv);
    std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

bool parsePositiveInt(const char* arg, int& outValue) {
    if (!arg || *arg == '\0') {
        return false;
    }
    const std::string_view sv(arg);
    if (!std::isdigit(static_cast<unsigned char>(sv.front()))) {
        return false;
    }
    long val = 0;
    const char* end = sv.data() + sv.size();
    const auto [ptr, ec] = std::from_chars(sv.data(), end, val, 10);
    if (ec != std::errc{} || ptr != end || val <= 0 || val > 16384) {
        return false;
    }
    outValue = static_cast<int>(val);
    return true;
}

bool parseNonNegativeInt(const char* arg, int& outValue) {
    if (!arg || *arg == '\0') {
        return false;
    }
    const std::string_view sv(arg);
    if (!std::isdigit(static_cast<unsigned char>(sv.front()))) {
        return false;
    }
    long val = 0;
    const char* end = sv.data() + sv.size();
    const auto [ptr, ec] = std::from_chars(sv.data(), end, val, 10);
    if (ec != std::errc{} || ptr != end || val < 0 || val > 100000) {
        return false;
    }
    outValue = static_cast<int>(val);
    return true;
}

bool parseNonNegativeUint64(const char* arg, uint64_t& outValue) {
    if (!arg || *arg == '\0') {
        return false;
    }
    const std::string_view sv(arg);
    if (!std::isdigit(static_cast<unsigned char>(sv.front()))) {
        return false;
    }
    uint64_t val = 0;
    const char* end = sv.data() + sv.size();
    const auto [ptr, ec] = std::from_chars(sv.data(), end, val, 10);
    if (ec != std::errc{} || ptr != end) {
        return false;
    }
    outValue = val;
    return true;
}

bool parseFiniteFloat(const char* arg, float& outValue) {
    if (!arg || *arg == '\0' || std::isspace(static_cast<unsigned char>(arg[0]))) {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    const float val = std::strtof(arg, &end);
    if (errno == ERANGE || end == arg || *end != '\0' || !std::isfinite(val)) {
        return false;
    }
    outValue = val;
    return true;
}

bool parseFiniteDouble(const char* arg, double& outValue) {
    if (!arg || *arg == '\0' || std::isspace(static_cast<unsigned char>(arg[0]))) {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    const double val = std::strtod(arg, &end);
    if (errno == ERANGE || end == arg || *end != '\0' || !std::isfinite(val)) {
        return false;
    }
    outValue = val;
    return true;
}

bool parseRenderMode(std::string_view raw, RenderMode& out) {
    const std::string s = toLowerCopy(raw);
    if (s == "lumen" || s == "lumengi" || s == "lumen_gi" || s == "lumen-gi" || s == "hybrid" || s == "hybridgi") {
        out = RenderMode::LumenGI;
        return true;
    }
    if (s == "raytracer" || s == "ray_tracer" || s == "ray-tracer" || s == "rt") {
        out = RenderMode::RayTracer;
        return true;
    }
    if (s == "pathtracer" || s == "path_tracer" || s == "path-tracer" || s == "pt") {
        out = RenderMode::PathTracer;
        return true;
    }
    if (s == "openpbr" || s == "pbr") {
        out = RenderMode::OpenPBR;
        return true;
    }
    if (s == "solid") {
        out = RenderMode::Solid;
        return true;
    }
    if (s == "wireframe" || s == "wire") {
        out = RenderMode::Wireframe;
        return true;
    }
    return false;
}

bool parsePathDenoiserMode(std::string_view raw, PathDenoiserMode& out) {
    const std::string s = toLowerCopy(raw);
    if (s == "svgf" || s == "atrous" || s == "mit" || s == "on" || s == "default") {
        out = PathDenoiserMode::SvgfAtrous;
        return true;
    }
    if (s == "off" || s == "none" || s == "raw") {
        out = PathDenoiserMode::Off;
        return true;
    }
    return false;
}

bool parseDebugView(std::string_view raw, DebugView& out) {
    const std::string s = toLowerCopy(raw);
    if (s == "final") {
        out = DebugView::Final;
        return true;
    }
    if (s == "albedo" || s == "basecolor") {
        out = DebugView::Albedo;
        return true;
    }
    if (s == "normal" || s == "normals") {
        out = DebugView::Normals;
        return true;
    }
    if (s == "roughness_metallic" || s == "roughness" || s == "metallic" || s == "rm") {
        out = DebugView::RoughnessMetallic;
        return true;
    }
    if (s == "direct" || s == "direct_lighting" || s == "directlighting") {
        out = DebugView::DirectLighting;
        return true;
    }
    if (s == "indirect" || s == "indirect_gi" || s == "indirectgi" || s == "gi") {
        out = DebugView::IndirectGI;
        return true;
    }
    if (s == "reflections" || s == "reflection" || s == "specular") {
        out = DebugView::Reflections;
        return true;
    }
    if (s == "surface_cache" || s == "surfacecache" || s == "cache") {
        out = DebugView::SurfaceCache;
        return true;
    }
    if (s == "motion" || s == "motion_vectors" || s == "motionvectors") {
        out = DebugView::MotionVectors;
        return true;
    }
    return false;
}

bool parseTonemapMode(std::string_view raw, TonemapMode& out) {
    const std::string s = toLowerCopy(raw);
    if (s == "aces") {
        out = TonemapMode::ACES;
        return true;
    }
    if (s == "agx") {
        out = TonemapMode::AgX;
        return true;
    }
    if (s == "none" || s == "linear") {
        out = TonemapMode::None;
        return true;
    }
    return false;
}

bool parsePresentMode(std::string_view raw, PresentModePreference& out) {
    const std::string s = toLowerCopy(raw);
    if (s == "fifo") {
        out = PresentModePreference::Fifo;
        return true;
    }
    if (s == "mailbox") {
        out = PresentModePreference::Mailbox;
        return true;
    }
    return false;
}

bool parseUpscalerBackend(std::string_view raw, UpscalerBackend& out) {
    const std::string s = toLowerCopy(raw);
    if (s == "none" || s == "off") {
        out = UpscalerBackend::None;
        return true;
    }
    if (s == "taau" || s == "builtin" || s == "builtintaau") {
        out = UpscalerBackend::BuiltinTAAU;
        return true;
    }
    if (s == "dlss") {
        out = UpscalerBackend::DLSS;
        return true;
    }
    if (s == "fsr") {
        out = UpscalerBackend::FSR;
        return true;
    }
    if (s == "xess") {
        out = UpscalerBackend::XeSS;
        return true;
    }
    return false;
}

bool parsePurposeMode(std::string_view raw, RenderPurposeMode& out) {
    const std::string s = toLowerCopy(raw);
    if (s == "render") {
        out = RenderPurposeMode::Render;
        return true;
    }
    if (s == "proxy") {
        out = RenderPurposeMode::Proxy;
        return true;
    }
    if (s == "both" || s == "render_and_proxy" || s == "renderandproxy" || s == "all") {
        out = RenderPurposeMode::RenderAndProxy;
        return true;
    }
    return false;
}

bool parseMaterialPurposeMode(std::string_view raw, MaterialPurposeMode& out) {
    const std::string s = toLowerCopy(raw);
    if (s == "full") {
        out = MaterialPurposeMode::Full;
        return true;
    }
    if (s == "preview") {
        out = MaterialPurposeMode::Preview;
        return true;
    }
    if (s == "all" || s == "allpurpose" || s == "all_purpose") {
        out = MaterialPurposeMode::AllPurpose;
        return true;
    }
    return false;
}

bool parseCurveMode(std::string_view raw, CurveTessellationMode& out) {
    const std::string s = toLowerCopy(raw);
    if (s == "auto") {
        out = CurveTessellationMode::Auto;
        return true;
    }
    if (s == "ribbon") {
        out = CurveTessellationMode::Ribbon;
        return true;
    }
    if (s == "tube" || s == "tubular") {
        out = CurveTessellationMode::Tubular;
        return true;
    }
    return false;
}

bool parseUiPanels(std::string_view raw, UiPanelVisibility& out) {
    if (raw.empty() || raw.front() == '-') {
        return false;
    }

    UiPanelVisibility parsed{};
    parsed.customized = true;
    parsed.stats = false;
    parsed.gi = false;
    parsed.outliner = false;
    parsed.skeleton = false;
    parsed.profiler = false;

    size_t pos = 0;
    while (pos <= raw.size()) {
        const size_t comma = raw.find(',', pos);
        const std::string_view tokenView =
            (comma == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, comma - pos);
        if (tokenView.empty()) {
            return false;
        }

        const std::string tok = toLowerCopy(tokenView);
        if (tok == "none") {
            parsed.stats = false;
            parsed.gi = false;
            parsed.outliner = false;
            parsed.skeleton = false;
            parsed.profiler = false;
        } else if (tok == "all") {
            parsed.stats = true;
            parsed.gi = true;
            parsed.outliner = true;
            parsed.skeleton = true;
            parsed.profiler = true;
        } else if (tok == "stats") {
            parsed.stats = true;
        } else if (tok == "gi" || tok == "lumen" || tok == "lumen_gi" || tok == "lumen-gi") {
            parsed.gi = true;
        } else if (tok == "outliner" || tok == "hierarchy") {
            parsed.outliner = true;
        } else if (tok == "skeleton" || tok == "skel") {
            parsed.skeleton = true;
        } else if (tok == "profiler" || tok == "telemetry") {
            parsed.profiler = true;
        } else {
            return false;
        }

        if (comma == std::string_view::npos) {
            break;
        }
        pos = comma + 1;
        if (pos == raw.size()) {
            return false; // Trailing comma
        }
    }

    out = parsed;
    return true;
}

bool looksLikeSignedInteger(const char* arg) {
    if (!arg || *arg == '\0') {
        return false;
    }
    size_t pos = 0;
    if (arg[0] == '+' || arg[0] == '-') {
        pos = 1;
        if (arg[1] == '\0') {
            return false;
        }
    }
    for (; arg[pos] != '\0'; ++pos) {
        if (!std::isdigit(static_cast<unsigned char>(arg[pos]))) {
            return false;
        }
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

void reportCliError(const std::string& msg, std::string* outError) {
    if (outError) {
        *outError = msg;
    } else {
        std::cerr << msg << "\n";
    }
}

} // namespace

void printCliUsage(const char* programName, std::ostream& out) {
    out << "Usage: " << (programName ? programName : "usd_vulkan_engine") << " [options] [path/to/scene.usda]\n\n"
        << "Options:\n"
        << "  -h, --help                Show this help message and exit\n"
        << "  --width <pixels>          Initial window width (default: 1280)\n"
        << "  --height <pixels>         Initial window height (default: 720)\n"
        << "  --headless                Create a hidden window for automated/headless runs\n"
        << "  --present-mode <mode>     Swapchain present mode: fifo (VSync) or mailbox (default: auto/mailbox)\n"
        << "  --frames <N>              Exit cleanly after rendering N frames (0 = unlimited)\n"
        << "  --max-frames <N>          Alias for --frames\n"
        << "  --no-validation           Disable Vulkan validation layers\n"
        << "  --render-mode <mode>      lumen (default), raytracer, pathtracer, openpbr, solid, wireframe\n"
        << "  --spp <N>                 Path Tracer samples per frame in [1, 64] (default: 1)\n"
        << "  --max-samples <N>         Path Tracer thermal idle cap in samples (0 = uncapped, default: 256)\n"
        << "  --pt-bounces <N>          Path Tracer max path depth in [1, 32] (default: 8)\n"
        << "  --rt-bounces <N>          Ray Tracer max reflection/refraction bounces in [1, 16] (default: 4)\n"
        << "  --rt-ao-samples <N>       Ray Tracer RTAO samples per pixel in [1, 16] (default: 2)\n"
        << "  --pt-denoiser <mode>      Path Tracer live denoiser: svgf (default MIT SVGF), off\n"
        << "  --debug-view <view>       final, albedo, normals, roughness_metallic, direct,\n"
        << "                            indirect, reflections, surface_cache, motion\n"
        << "  --tonemap <mode>          aces (default), agx, none\n"
        << "  --no-rt                   Force-disable hardware ray tracing (run fallback GI)\n"
        << "  --upscaler <backend>      none (default), taau, dlss, fsr, xess\n"
        << "  --upscale-scale <float>   Internal render scale in [0.5, 1.0] (e.g. 0.67)\n"
        << "  --gpu-skinning            Enable GPU compute skeletal skinning + in-place BLAS refit\n"
        << "  --no-gpu-culling          Disable GPU frustum culling & indirect multi-draw\n"
        << "  --mtlx-live-shaders       Enable live compiled MaterialX G-Buffer pipelines\n"
        << "  --async-compute           Enable dedicated async compute queue timeline sync\n"
        << "  --mt-recording            Enable multi-threaded secondary command buffer recording\n"
        << "  --shader-hot-reload       Enable live GLSL shader hot-reload file watcher\n"
        << "  --scene <path>            Path to USD/MaterialX scene (same as positional arg)\n"
        << "  --camera <index|name|path> Select authored UsdGeomCamera by index, name, or prim path\n"
        << "  --frame <timeCode>        Evaluate / seek to USD timeCode on startup\n"
        << "  --start-frame <frame>     Alias for --frame\n"
        << "  --purpose <mode>          render (default), proxy, both\n"
        << "  --mat-purpose <mode>      full (default), preview, all\n"
        << "  --curves <mode>           auto (default), ribbon, tube\n"
        << "  --max-curve-verts <N>     Global BasisCurves vertex budget (default: 3000000)\n"
        << "  --max-tex-dim <N>         Maximum resident texture dimension cap (e.g. 1024, 2048)\n"
        << "  --vram-budget-mb <MB>     Texture VRAM budget in MiB (default: auto min(3.5 GiB, 35% VRAM))\n"
        << "  --acescg-exr              Convert color-channel OpenEXR maps from ACEScg (AP1) to Linear Rec.709\n"
        << "  --exposure <value>        Linear exposure multiplier (default: 1.0)\n"
        << "  --pause                   Start with animation paused\n"
        << "  --screenshot <out.png>    Save tonemapped PNG screenshot after final frame\n"
        << "  --screenshot-ui <out.png> Save full-window PNG with ImGui UI composited\n"
        << "  --ui-panels <csv>         Initial panels: none,stats,gi,outliner,skeleton,profiler,all\n"
        << "  --select-prim <path>      Pre-select a USD prim in the Scene Outliner\n"
        << "  --exr-out <out.exr>       Save linear HDR EXR capture after final frame\n"
        << "  --wireframe               Shortcut for --render-mode wireframe\n";
}

bool parseCommandLineArgs(int argc, const char* const* argv, CliOptions& opts, std::string* outError) {
    opts = CliOptions{};
    if (outError) {
        outError->clear();
    }

    for (int i = 1; i < argc; ++i) {
        if (!argv || !argv[i]) {
            continue;
        }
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
            opts.renderMode = RenderMode::Wireframe;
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
        } else if (arg == "--acescg-exr") {
            opts.convertExrAcesCgToLinearSrgb = true;
        } else if (arg == "--scene" && i + 1 < argc) {
            const char* val = argv[++i];
            if (!val || val[0] == '\0' || val[0] == '-') {
                reportCliError("Invalid --scene value", outError);
                return false;
            }
            opts.assetPath = val;
        } else if (arg == "--purpose" && i + 1 < argc) {
            if (!parsePurposeMode(argv[++i], opts.sceneLoadOptions.purposeMode)) {
                reportCliError("Invalid --purpose value (expected: render, proxy, both)", outError);
                return false;
            }
        } else if (arg == "--mat-purpose" && i + 1 < argc) {
            if (!parseMaterialPurposeMode(argv[++i], opts.sceneLoadOptions.materialPurposeMode)) {
                reportCliError("Invalid --mat-purpose value (expected: full, preview, all)", outError);
                return false;
            }
        } else if (arg == "--curves" && i + 1 < argc) {
            if (!parseCurveMode(argv[++i], opts.sceneLoadOptions.curveMode)) {
                reportCliError("Invalid --curves value (expected: auto, ribbon, tube)", outError);
                return false;
            }
        } else if (arg == "--max-curve-verts" && i + 1 < argc) {
            uint64_t val = 0;
            if (!parseNonNegativeUint64(argv[++i], val)) {
                reportCliError("Invalid --max-curve-verts value", outError);
                return false;
            }
            opts.sceneLoadOptions.maxCurveVerticesBudget = val;
        } else if (arg == "--max-tex-dim" && i + 1 < argc) {
            int val = 0;
            if (!parsePositiveInt(argv[++i], val)) {
                reportCliError("Invalid --max-tex-dim value (expected 1..16384)", outError);
                return false;
            }
            opts.maxTextureDimension = static_cast<uint32_t>(val);
        } else if (arg == "--vram-budget-mb" && i + 1 < argc) {
            uint64_t val = 0;
            if (!parseNonNegativeUint64(argv[++i], val) || val == 0u || val > 65536u) {
                reportCliError("Invalid --vram-budget-mb value (expected 1..65536)", outError);
                return false;
            }
            opts.vramBudgetMB = val;
        } else if (arg == "--upscaler" && i + 1 < argc) {
            if (!parseUpscalerBackend(argv[++i], opts.upscalerConfig.backend)) {
                reportCliError("Invalid --upscaler value (expected: none, taau, dlss, fsr, xess)", outError);
                return false;
            }
        } else if (arg == "--upscale-scale" && i + 1 < argc) {
            float scale = 1.0f;
            if (!parseFiniteFloat(argv[++i], scale) || scale < 0.5f || scale > 1.0f) {
                reportCliError("Invalid --upscale-scale value (expected float in [0.5, 1.0])", outError);
                return false;
            }
            opts.upscalerConfig.renderScale = scale;
        } else if (arg == "--width" && i + 1 < argc) {
            if (!parsePositiveInt(argv[++i], opts.width)) {
                reportCliError("Invalid --width value", outError);
                return false;
            }
        } else if (arg == "--height" && i + 1 < argc) {
            if (!parsePositiveInt(argv[++i], opts.height)) {
                reportCliError("Invalid --height value", outError);
                return false;
            }
        } else if ((arg == "--frames" || arg == "--max-frames") && i + 1 < argc) {
            if (!parseNonNegativeUint64(argv[++i], opts.maxFrames)) {
                reportCliError("Invalid --frames value", outError);
                return false;
            }
            opts.framesExplicitlySet = true;
        } else if (arg == "--render-mode" && i + 1 < argc) {
            if (!parseRenderMode(argv[++i], opts.renderMode)) {
                reportCliError("Invalid --render-mode value", outError);
                return false;
            }
        } else if (arg == "--spp" && i + 1 < argc) {
            int val = 0;
            if (!parsePositiveInt(argv[++i], val) || val > 64) {
                reportCliError("Invalid --spp value (expected 1..64)", outError);
                return false;
            }
            opts.ptSamplesPerFrame = static_cast<uint32_t>(val);
        } else if (arg == "--max-samples" && i + 1 < argc) {
            uint64_t val = 0;
            if (!parseNonNegativeUint64(argv[++i], val) || val > 1000000u) {
                reportCliError("Invalid --max-samples value (expected 0..1000000)", outError);
                return false;
            }
            opts.maxAccumulatedSamples = static_cast<uint32_t>(val);
            opts.maxAccumulatedSamplesExplicitlySet = true;
        } else if (arg == "--pt-bounces" && i + 1 < argc) {
            int val = 0;
            if (!parsePositiveInt(argv[++i], val) || val > 32) {
                reportCliError("Invalid --pt-bounces value (expected 1..32)", outError);
                return false;
            }
            opts.ptMaxBounces = static_cast<uint32_t>(val);
        } else if (arg == "--rt-bounces" && i + 1 < argc) {
            int val = 0;
            if (!parsePositiveInt(argv[++i], val) || val > 16) {
                reportCliError("Invalid --rt-bounces value (expected 1..16)", outError);
                return false;
            }
            opts.rtMaxBounces = static_cast<uint32_t>(val);
        } else if (arg == "--rt-ao-samples" && i + 1 < argc) {
            int val = 0;
            if (!parsePositiveInt(argv[++i], val) || val > 16) {
                reportCliError("Invalid --rt-ao-samples value (expected 1..16)", outError);
                return false;
            }
            opts.rtAoSamples = static_cast<uint32_t>(val);
        } else if (arg == "--pt-denoiser" && i + 1 < argc) {
            if (!parsePathDenoiserMode(argv[++i], opts.ptDenoiserMode)) {
                reportCliError("Invalid --pt-denoiser value (expected: svgf, off)", outError);
                return false;
            }
        } else if (arg == "--debug-view" && i + 1 < argc) {
            if (!parseDebugView(argv[++i], opts.debugView)) {
                reportCliError("Invalid --debug-view value", outError);
                return false;
            }
        } else if (arg == "--tonemap" && i + 1 < argc) {
            if (!parseTonemapMode(argv[++i], opts.tonemapMode)) {
                reportCliError("Invalid --tonemap value", outError);
                return false;
            }
        } else if (arg == "--present-mode" && i + 1 < argc) {
            if (!parsePresentMode(argv[++i], opts.presentMode)) {
                reportCliError("Invalid --present-mode value (expected: fifo, mailbox)", outError);
                return false;
            }
        } else if (arg == "--camera" && i + 1 < argc) {
            const char* camArg = argv[++i];
            if (!camArg || camArg[0] == '\0') {
                reportCliError("Invalid --camera value", outError);
                return false;
            }
            if (looksLikeSignedInteger(camArg)) {
                if (!parseNonNegativeInt(camArg, opts.cameraIndex)) {
                    reportCliError("Invalid --camera value", outError);
                    return false;
                }
                opts.cameraName.clear();
            } else if (camArg[0] == '-') {
                reportCliError("Invalid --camera value", outError);
                return false;
            } else {
                opts.cameraName = camArg;
            }
        } else if (arg == "--exposure" && i + 1 < argc) {
            if (!parseFiniteFloat(argv[++i], opts.exposure) || opts.exposure <= 0.0f) {
                reportCliError("Invalid --exposure value", outError);
                return false;
            }
        } else if ((arg == "--start-frame" || arg == "--frame") && i + 1 < argc) {
            if (!parseFiniteDouble(argv[++i], opts.startFrame)) {
                reportCliError("Invalid --frame / --start-frame value", outError);
                return false;
            }
            opts.hasStartFrame = true;
            opts.sceneLoadOptions.initialTimeCode = opts.startFrame;
        } else if (arg == "--screenshot" && i + 1 < argc) {
            const char* val = argv[++i];
            if (!val || val[0] == '\0' || val[0] == '-') {
                reportCliError("Invalid --screenshot value", outError);
                return false;
            }
            opts.screenshotPath = val;
        } else if (arg == "--screenshot-ui" && i + 1 < argc) {
            const char* val = argv[++i];
            if (!val || val[0] == '\0' || val[0] == '-') {
                reportCliError("Invalid --screenshot-ui value", outError);
                return false;
            }
            opts.screenshotUiPath = val;
        } else if (arg == "--ui-panels" && i + 1 < argc) {
            const char* val = argv[++i];
            if (!val || !parseUiPanels(val, opts.uiPanels)) {
                reportCliError(
                    "Invalid --ui-panels value (expected CSV of: none, stats, gi, outliner, skeleton, profiler, all)",
                    outError);
                return false;
            }
        } else if (arg == "--select-prim" && i + 1 < argc) {
            const char* val = argv[++i];
            if (!val || val[0] == '\0' || val[0] == '-') {
                reportCliError("Invalid --select-prim value", outError);
                return false;
            }
            opts.selectPrimPath = val;
        } else if (arg == "--exr-out" && i + 1 < argc) {
            const char* val = argv[++i];
            if (!val || val[0] == '\0' || val[0] == '-') {
                reportCliError("Invalid --exr-out value", outError);
                return false;
            }
            opts.exrOutPath = val;
        } else if (!arg.empty() && arg[0] == '-') {
            reportCliError(std::string("Unknown or incomplete option: ") + std::string(arg), outError);
            return false;
        } else {
            if (!opts.assetPath.empty()) {
                reportCliError(std::string("Unexpected extra positional argument: ") + std::string(arg), outError);
                return false;
            }
            opts.assetPath = std::string(arg);
        }
    }

    if (opts.headless && !opts.framesExplicitlySet &&
        (!opts.screenshotPath.empty() || !opts.screenshotUiPath.empty() || !opts.exrOutPath.empty())) {
        opts.maxFrames = 24;
    }

    if (opts.headless && opts.renderMode == RenderMode::PathTracer && !opts.maxAccumulatedSamplesExplicitlySet &&
        opts.maxFrames > 0u) {
        const uint64_t requestedSamples = opts.maxFrames * static_cast<uint64_t>(opts.ptSamplesPerFrame);
        if (requestedSamples > opts.maxAccumulatedSamples) {
            opts.maxAccumulatedSamples = static_cast<uint32_t>(std::min<uint64_t>(requestedSamples, 1000000ull));
        }
    }

    return true;
}

bool parseCommandLineArgs(int argc, char* argv[], CliOptions& opts, std::string* outError) {
    return parseCommandLineArgs(argc, static_cast<const char* const*>(argv), opts, outError);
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
        std::filesystem::path("data") / "scenes" / "spinning_cube.usda",
    };

    for (const auto& rel : defaults) {
        for (const auto& root : roots) {
            const auto candidate = root / rel;
            if (std::filesystem::exists(candidate, ec)) {
                return candidate.string();
            }
        }
    }

    return (std::filesystem::path("data") / "scenes" / "spinning_cube.usda").string();
}

} // namespace usd_vk
