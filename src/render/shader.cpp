#include "shader.hpp"
#include "shader_compiler.hpp"
#include "vulkan_context.hpp"

#include <spdlog/spdlog.h>
#include <cstring>
#include <fstream>
#include <utility>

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

namespace usd_vk {

namespace {

std::filesystem::path getCurrentExecutablePath() {
    std::error_code ec;
#if defined(_WIN32)
    std::vector<char> buf(MAX_PATH, '\0');
    DWORD len = GetModuleFileNameA(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    while (len > 0 && len == buf.size() && buf.size() < 32768) {
        buf.resize(buf.size() * 2, '\0');
        len = GetModuleFileNameA(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    }
    if (len > 0 && len < buf.size()) {
        return std::filesystem::path(std::string(buf.data(), len));
    }
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size > 0) {
        std::string buf(size, '\0');
        if (_NSGetExecutablePath(buf.data(), &size) == 0) {
            const auto canonical = std::filesystem::weakly_canonical(std::filesystem::path(buf.c_str()), ec);
            return ec ? std::filesystem::path(buf.c_str()) : canonical;
        }
    }
#elif defined(__linux__)
    const auto selfExe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !selfExe.empty()) {
        return selfExe;
    }
#endif
    return {};
}

} // namespace

Shader::~Shader() {
    destroyModule();
}

Shader::Shader(Shader&& other) noexcept
    : m_device(std::exchange(other.m_device, vk::Device()))
    , m_shaderModule(std::exchange(other.m_shaderModule, vk::ShaderModule()))
    , m_stage(other.m_stage)
    , m_path(std::move(other.m_path))
    , m_lastWriteTime(other.m_lastWriteTime)
    , m_initialized(std::exchange(other.m_initialized, false))
    , m_isGLSL(std::exchange(other.m_isGLSL, false))
{
    other.m_path.clear();
}

Shader& Shader::operator=(Shader&& other) noexcept {
    if (this != &other) {
        destroyModule();

        m_device = std::exchange(other.m_device, vk::Device());
        m_shaderModule = std::exchange(other.m_shaderModule, vk::ShaderModule());
        m_stage = other.m_stage;
        m_path = std::move(other.m_path);
        m_lastWriteTime = other.m_lastWriteTime;
        m_initialized = std::exchange(other.m_initialized, false);
        m_isGLSL = std::exchange(other.m_isGLSL, false);

        other.m_path.clear();
    }
    return *this;
}

void Shader::destroyModule() {
    if (m_shaderModule && m_device) {
        m_device.destroyShaderModule(m_shaderModule);
    }
    m_shaderModule = vk::ShaderModule();
    m_device = vk::Device();
    m_initialized = false;
    m_isGLSL = false;
}

std::string Shader::resolveShaderPath(const std::string& path) {
    namespace fs = std::filesystem;
    if (path.empty()) {
        return path;
    }

    std::error_code ec;
    fs::path inputPath(path);
    if (fs::exists(inputPath, ec) && !ec) {
        return path;
    }

    // Preserve shader subdirectory suffix (e.g. "gi/lumen_gather.comp") after any leading
    // "src/shaders/" or "shaders/" prefix before falling back to bare filename.
    fs::path filename = inputPath.filename();
    std::vector<fs::path> relCandidates;
    {
        const std::string generic = inputPath.generic_string();
        constexpr const char* kMarkers[] = {"src/shaders/", "shaders/"};
        for (const char* marker : kMarkers) {
            const size_t pos = generic.rfind(marker);
            if (pos != std::string::npos) {
                const std::string sub = generic.substr(pos + std::strlen(marker));
                if (!sub.empty()) {
                    relCandidates.emplace_back(sub);
                }
                break;
            }
        }
        if (inputPath.is_relative() && inputPath != filename) {
            relCandidates.push_back(inputPath);
        }
        relCandidates.push_back(filename);
    }

    std::vector<fs::path> searchRoots;

    // Executable directory (cross-platform: Windows / macOS / Linux)
    fs::path exePath = getCurrentExecutablePath();
    if (!exePath.empty()) {
        fs::path exeDir = exePath.parent_path();
        searchRoots.push_back(exeDir / "shaders");
        searchRoots.push_back(exeDir / ".." / "shaders");
        searchRoots.push_back(exeDir / ".." / ".." / "shaders");
        searchRoots.push_back(exeDir / ".." / ".." / ".." / "src" / "shaders");
        searchRoots.push_back(exeDir / ".." / ".." / "src" / "shaders");
        searchRoots.push_back(exeDir / ".." / "src" / "shaders");
    }

    // Working-directory candidates
    fs::path cwd = fs::current_path(ec);
    if (!ec && !cwd.empty()) {
        searchRoots.push_back(cwd / "shaders");
        searchRoots.push_back(cwd / "build" / "shaders");
        searchRoots.push_back(cwd / "src" / "shaders");
        searchRoots.push_back(cwd / ".." / "shaders");
        searchRoots.push_back(cwd / ".." / "src" / "shaders");
    }

    for (const auto& rel : relCandidates) {
        for (const auto& root : searchRoots) {
            fs::path candidate = root / rel;
            if (fs::exists(candidate, ec) && !ec) {
                return fs::weakly_canonical(candidate, ec).string();
            }
        }
    }

    return path;
}

bool Shader::loadFromSPIRV(VulkanContext& context, const std::string& path, Stage stage) {
    if (m_initialized) {
        SPDLOG_ERROR("Shader: Already initialized");
        return false;
    }

    const std::string resolvedPath = resolveShaderPath(path);

    std::vector<uint32_t> spirvCode;
    if (!loadSPIRVFile(resolvedPath, spirvCode)) {
        return false;
    }

    vk::ShaderModule module;
    if (!createShaderModule(context, spirvCode, module)) {
        return false;
    }

    m_device = context.getDevice();
    m_shaderModule = module;
    m_stage = stage;
    m_path = resolvedPath;
    m_isGLSL = false;
    m_initialized = true;
    updateLastWriteTime();
    SPDLOG_INFO("Shader: Loaded SPIR-V shader: {} ({})", m_path, getStageName(stage));
    return true;
}

bool Shader::loadFromGLSL(VulkanContext& context, const std::string& path, Stage stage) {
    if (m_initialized) {
        SPDLOG_ERROR("Shader: Already initialized");
        return false;
    }

    const std::string resolvedPath = resolveShaderPath(path);

    ShaderCompiler::CompileResult compiled = ShaderCompiler::compileGLSLFile(resolvedPath, stage);
    if (!compiled.success) {
        SPDLOG_ERROR("Shader: Failed to compile GLSL '{}': {}", resolvedPath, compiled.errorMessage);
        return false;
    }

    vk::ShaderModule module;
    if (!createShaderModule(context, compiled.spirvCode, module)) {
        return false;
    }

    m_device = context.getDevice();
    m_shaderModule = module;
    m_stage = stage;
    m_path = resolvedPath;
    m_isGLSL = true;
    m_initialized = true;
    updateLastWriteTime();
    SPDLOG_INFO("Shader: Compiled and loaded GLSL shader: {} ({})", m_path, getStageName(stage));
    return true;
}

bool Shader::checkForReload(VulkanContext& context) {
    if (!m_initialized || !m_isGLSL || m_path.empty()) {
        return false;
    }

    std::error_code ec;
    auto currentTime = std::filesystem::last_write_time(m_path, ec);
    if (ec || currentTime <= m_lastWriteTime) {
        return false;
    }

    SPDLOG_INFO("Shader: Detected modification in {}, recompiling via shaderc...", m_path);

    // Compile before stalling the GPU so syntax errors don't disturb running frames
    ShaderCompiler::CompileResult compiled = ShaderCompiler::compileGLSLFile(m_path, m_stage);
    if (!compiled.success) {
        SPDLOG_ERROR("Shader: Hot-reload compilation failed for '{}': {}", m_path, compiled.errorMessage);
        // Update timestamp so we don't spam error logs every frame until the file is edited again
        m_lastWriteTime = currentTime;
        return false;
    }

    vk::ShaderModule newModule;
    if (!createShaderModule(context, compiled.spirvCode, newModule)) {
        m_lastWriteTime = currentTime;
        return false;
    }

    // Ensure the GPU is idle before destroying the old shader module
    context.waitIdle();

    if (m_shaderModule) {
        context.getDevice().destroyShaderModule(m_shaderModule);
    }

    m_device = context.getDevice();
    m_shaderModule = newModule;
    m_lastWriteTime = currentTime;
    SPDLOG_INFO("Shader: Successfully hot-reloaded {}", m_path);
    return true;
}

void Shader::cleanup(VulkanContext& context) {
    vk::Device device = context.getDevice() ? context.getDevice() : m_device;
    if (m_shaderModule && device) {
        device.destroyShaderModule(m_shaderModule);
    }

    m_shaderModule = vk::ShaderModule();
    m_device = vk::Device();
    m_initialized = false;
    m_path.clear();
    m_isGLSL = false;
    m_lastWriteTime = {};
}

vk::ShaderStageFlagBits Shader::getVkStage() const {
    switch (m_stage) {
        case Stage::Vertex:         return vk::ShaderStageFlagBits::eVertex;
        case Stage::Fragment:       return vk::ShaderStageFlagBits::eFragment;
        case Stage::Geometry:       return vk::ShaderStageFlagBits::eGeometry;
        case Stage::TessControl:    return vk::ShaderStageFlagBits::eTessellationControl;
        case Stage::TessEvaluation: return vk::ShaderStageFlagBits::eTessellationEvaluation;
        case Stage::Compute:        return vk::ShaderStageFlagBits::eCompute;
        default:                    return vk::ShaderStageFlagBits::eVertex;
    }
}

const char* Shader::getStageExtension(Stage stage) {
    switch (stage) {
        case Stage::Vertex:         return ".vert";
        case Stage::Fragment:       return ".frag";
        case Stage::Geometry:       return ".geom";
        case Stage::TessControl:    return ".tesc";
        case Stage::TessEvaluation: return ".tese";
        case Stage::Compute:        return ".comp";
        default:                    return ".vert";
    }
}

const char* Shader::getStageName(Stage stage) {
    switch (stage) {
        case Stage::Vertex:         return "vertex";
        case Stage::Fragment:       return "fragment";
        case Stage::Geometry:       return "geometry";
        case Stage::TessControl:    return "tess_control";
        case Stage::TessEvaluation: return "tess_evaluation";
        case Stage::Compute:        return "compute";
        default:                    return "unknown";
    }
}

bool Shader::createShaderModule(VulkanContext& context,
                                const std::vector<uint32_t>& spirvCode,
                                vk::ShaderModule& outModule) {
    if (spirvCode.empty()) {
        SPDLOG_ERROR("Shader: Empty SPIR-V code");
        return false;
    }

    if (spirvCode[0] != 0x07230203u) {
        SPDLOG_ERROR("Shader: Invalid SPIR-V magic number: {:#x}", spirvCode[0]);
        return false;
    }

    vk::Device device = context.getDevice();
    if (!device) {
        SPDLOG_ERROR("Shader: Invalid Vulkan device");
        return false;
    }

    vk::ShaderModuleCreateInfo createInfo{};
    createInfo.setCodeSize(spirvCode.size() * sizeof(uint32_t));
    createInfo.setPCode(spirvCode.data());

    vk::Result result = device.createShaderModule(&createInfo, nullptr, &outModule);
    if (result != vk::Result::eSuccess) {
        SPDLOG_ERROR("Shader: createShaderModule failed: {}", vk::to_string(result));
        return false;
    }

    return true;
}

bool Shader::loadSPIRVFile(const std::string& path, std::vector<uint32_t>& outCode) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        SPDLOG_ERROR("Shader: Failed to open SPIR-V file: {}", path);
        return false;
    }

    std::streampos pos = file.tellg();
    if (pos <= 0) {
        SPDLOG_ERROR("Shader: Empty SPIR-V file: {}", path);
        return false;
    }

    size_t fileSize = static_cast<size_t>(pos);
    if (fileSize % sizeof(uint32_t) != 0) {
        SPDLOG_ERROR("Shader: Invalid SPIR-V file size {} (not a multiple of 4): {}", fileSize, path);
        return false;
    }

    file.seekg(0);
    outCode.resize(fileSize / sizeof(uint32_t));
    file.read(reinterpret_cast<char*>(outCode.data()), static_cast<std::streamsize>(fileSize));

    if (!file) {
        SPDLOG_ERROR("Shader: Failed to read SPIR-V file: {}", path);
        outCode.clear();
        return false;
    }

    return true;
}

void Shader::updateLastWriteTime() {
    std::error_code ec;
    m_lastWriteTime = std::filesystem::last_write_time(m_path, ec);
    if (ec) {
        SPDLOG_WARN("Shader: Failed to query last write time for: {}", m_path);
    }
}

} // namespace usd_vk
