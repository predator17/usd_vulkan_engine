#include "render/shader_loader.hpp"
#include "core/path_utils.hpp"
#include "render/shader_compiler.hpp"

#include <spdlog/spdlog.h>

#include <fstream>
#include <string>

namespace usd_vk {

namespace {

constexpr uint32_t kSpirvMagic = 0x07230203u;

} // namespace

std::filesystem::path resolveShaderFile(std::string_view relPath) {
    namespace fs = std::filesystem;
    if (relPath.empty()) {
        return {};
    }

    std::error_code ec;
    fs::path inputPath(relPath);
    if (fs::exists(inputPath, ec) && !ec) {
        return inputPath;
    }

    std::vector<fs::path> roots;
    if (const fs::path exeDir = getExecutableDirectory(); !exeDir.empty()) {
        fs::path d = exeDir;
        for (int i = 0; i < 6 && !d.empty(); ++i) {
            roots.push_back(d);
            if (d == d.parent_path()) {
                break;
            }
            d = d.parent_path();
        }
    }

    if (fs::path cwd = fs::current_path(ec); !ec && !cwd.empty()) {
        roots.push_back(cwd);
        roots.push_back(cwd / "build");
        fs::path parent = cwd.parent_path();
        for (int i = 0; i < 4 && !parent.empty(); ++i) {
            roots.push_back(parent);
            if (parent == parent.parent_path()) {
                break;
            }
            parent = parent.parent_path();
        }
    }

    for (const auto& root : roots) {
        const fs::path cand = root / inputPath;
        if (fs::exists(cand, ec) && !ec) {
            fs::path canonical = fs::weakly_canonical(cand, ec);
            return ec ? cand : canonical;
        }
    }
    return {};
}

bool readSpirvBinary(const std::filesystem::path& path, std::vector<uint32_t>& outCode) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) {
        return false;
    }
    const std::streampos size = in.tellg();
    if (size <= 0 || (static_cast<size_t>(size) % sizeof(uint32_t)) != 0u) {
        return false;
    }
    in.seekg(0);
    std::vector<uint32_t> words(static_cast<size_t>(size) / sizeof(uint32_t));
    in.read(reinterpret_cast<char*>(words.data()), size);
    if (!in.good() || words.empty() || words[0] != kSpirvMagic) {
        return false;
    }
    outCode = std::move(words);
    return true;
}

vk::ShaderModule createShaderModuleFromSpirv(vk::Device device,
                                             std::span<const uint32_t> spirv) {
    if (!device || spirv.empty() || spirv[0] != kSpirvMagic) {
        return vk::ShaderModule();
    }
    vk::ShaderModuleCreateInfo ci{};
    ci.setCodeSize(spirv.size() * sizeof(uint32_t));
    ci.setPCode(spirv.data());

    vk::ShaderModule mod;
    if (device.createShaderModule(&ci, nullptr, &mod) != vk::Result::eSuccess) {
        return vk::ShaderModule();
    }
    return mod;
}

vk::ShaderModule loadShaderModule(vk::Device device,
                                  std::string_view relGlslPath,
                                  std::string_view relSpvPath,
                                  Shader::Stage stage,
                                  std::string_view logTag) {
    if (!device) {
        return vk::ShaderModule();
    }

    std::vector<uint32_t> spirv;
    if (!relSpvPath.empty()) {
        if (const auto spvPath = resolveShaderFile(relSpvPath); !spvPath.empty()) {
            (void)readSpirvBinary(spvPath, spirv);
        }
    }

    if (spirv.empty() && !relGlslPath.empty()) {
        const auto glslPath = resolveShaderFile(relGlslPath);
        if (glslPath.empty()) {
            SPDLOG_ERROR("{}: Could not locate shader '{}' or '{}'", logTag, relSpvPath, relGlslPath);
            return vk::ShaderModule();
        }

        std::vector<std::string> includeDirs;
        const std::filesystem::path parentDir = glslPath.parent_path();
        if (!parentDir.empty()) {
            includeDirs.push_back(parentDir.string());
            if (parentDir.has_parent_path()) {
                includeDirs.push_back(parentDir.parent_path().string());
            }
        }
        if (const auto shaderRootMarker = resolveShaderFile("src/shaders/openpbr_bsdf.glsl");
            !shaderRootMarker.empty()) {
            includeDirs.push_back(shaderRootMarker.parent_path().string());
        }

        auto compiled = ShaderCompiler::compileGLSLFile(glslPath.string(), stage, includeDirs, false);
        if (!compiled.success) {
            SPDLOG_ERROR("{}: GLSL compile failed for '{}': {}",
                         logTag, glslPath.string(), compiled.errorMessage);
            return vk::ShaderModule();
        }
        spirv = std::move(compiled.spirvCode);
    }

    return createShaderModuleFromSpirv(device, spirv);
}

} // namespace usd_vk
