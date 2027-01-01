#include "shader_compiler.hpp"

#include <shaderc/shaderc.hpp>
#include <spdlog/spdlog.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>

namespace usd_vk {

namespace {

shaderc_shader_kind toShadercKind(Shader::Stage stage) {
    switch (stage) {
    case Shader::Stage::Vertex: return shaderc_glsl_vertex_shader;
    case Shader::Stage::Fragment: return shaderc_glsl_fragment_shader;
    case Shader::Stage::Geometry: return shaderc_glsl_geometry_shader;
    case Shader::Stage::TessControl: return shaderc_glsl_tess_control_shader;
    case Shader::Stage::TessEvaluation: return shaderc_glsl_tess_evaluation_shader;
    case Shader::Stage::Compute: return shaderc_glsl_compute_shader;
    case Shader::Stage::Raygen: return shaderc_glsl_raygen_shader;
    case Shader::Stage::Miss: return shaderc_glsl_miss_shader;
    case Shader::Stage::ClosestHit: return shaderc_glsl_closesthit_shader;
    case Shader::Stage::AnyHit: return shaderc_glsl_anyhit_shader;
    case Shader::Stage::Intersection: return shaderc_glsl_intersection_shader;
    default: return shaderc_glsl_vertex_shader;
    }
}

class FileIncluder final : public shaderc::CompileOptions::IncluderInterface {
public:
    explicit FileIncluder(std::vector<std::string> includeDirs) : m_includeDirs(std::move(includeDirs)) {}

    shaderc_include_result* GetInclude(const char* requestedSource, shaderc_include_type type,
                                       const char* requestingSource, size_t /*includeDepth*/) override {
        namespace fs = std::filesystem;

        auto result = std::make_unique<shaderc_include_result>();
        auto storage = std::make_unique<IncludeStorage>();
        result->user_data = storage.get();

        std::vector<fs::path> candidates;
        if (type == shaderc_include_type_relative && requestingSource && requestingSource[0] != '\0') {
            fs::path reqDir = fs::path(requestingSource).parent_path();
            if (!reqDir.empty()) {
                candidates.push_back(reqDir / requestedSource);
            }
        }

        for (const auto& dir : m_includeDirs) {
            if (!dir.empty()) {
                candidates.push_back(fs::path(dir) / requestedSource);
            }
        }
        candidates.emplace_back(requestedSource);

        std::error_code ec;
        for (const auto& candidate : candidates) {
            if (fs::exists(candidate, ec) && !ec && fs::is_regular_file(candidate, ec)) {
                std::ifstream in(candidate, std::ios::binary);
                if (in.is_open()) {
                    std::ostringstream ss;
                    ss << in.rdbuf();
                    storage->path = fs::weakly_canonical(candidate, ec).string();
                    if (ec) {
                        storage->path = candidate.string();
                    }
                    storage->content = ss.str();

                    result->source_name = storage->path.c_str();
                    result->source_name_length = storage->path.size();
                    result->content = storage->content.c_str();
                    result->content_length = storage->content.size();
                    result->user_data = storage.release();
                    return result.release();
                }
            }
        }

        storage->content =
            std::string("Shader include file not found: ") + (requestedSource ? requestedSource : "<null>");
        result->source_name = "";
        result->source_name_length = 0;
        result->content = storage->content.c_str();
        result->content_length = storage->content.size();
        result->user_data = storage.release();
        return result.release();
    }

    void ReleaseInclude(shaderc_include_result* data) override {
        if (data) {
            std::unique_ptr<IncludeStorage> ownedStorage(static_cast<IncludeStorage*>(data->user_data));
            std::unique_ptr<shaderc_include_result> ownedResult(data);
        }
    }

private:
    struct IncludeStorage {
        std::string path;
        std::string content;
    };

    std::vector<std::string> m_includeDirs;
};

} // namespace

bool ShaderCompiler::isCompilerAvailable() {
    shaderc::Compiler compiler;
    return compiler.IsValid();
}

ShaderCompiler::CompileResult ShaderCompiler::compileGLSL(const std::string& glslCode, Shader::Stage stage,
                                                          const std::string& sourceName,
                                                          const std::vector<std::string>& includeDirs, bool optimize) {
    if (glslCode.empty()) {
        return CompileResult::error("Empty GLSL source");
    }

    shaderc::Compiler compiler;
    if (!compiler.IsValid()) {
        return CompileResult::error("shaderc::Compiler failed to initialize");
    }

    shaderc::CompileOptions options;
    options.SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
    options.SetTargetSpirv(shaderc_spirv_version_1_6);
    options.SetOptimizationLevel(optimize ? shaderc_optimization_level_performance : shaderc_optimization_level_zero);
    if (!optimize) {
        options.SetGenerateDebugInfo();
    }
    options.SetIncluder(std::make_unique<FileIncluder>(includeDirs));

    const std::string effectiveName = sourceName.empty() ? "inline_shader" : sourceName;
    shaderc::SpvCompilationResult result = compiler.CompileGlslToSpv(
        glslCode.data(), glslCode.size(), toShadercKind(stage), effectiveName.c_str(), "main", options);

    if (result.GetCompilationStatus() != shaderc_compilation_status_success) {
        std::string errMsg = result.GetErrorMessage();
        if (errMsg.empty()) {
            errMsg = "Unknown shaderc compilation failure";
        }
        SPDLOG_ERROR("ShaderCompiler: Compilation failed for '{}':\n{}", effectiveName, errMsg);
        return CompileResult::error(std::move(errMsg));
    }

    if (result.GetNumWarnings() > 0) {
        SPDLOG_WARN("ShaderCompiler: Warnings compiling '{}':\n{}", effectiveName, result.GetErrorMessage());
    }

    std::vector<uint32_t> spirv(result.cbegin(), result.cend());
    if (spirv.empty() || spirv[0] != 0x07230203u) {
        return CompileResult::error("shaderc produced empty or invalid SPIR-V output");
    }

    return CompileResult::ok(std::move(spirv));
}

ShaderCompiler::CompileResult ShaderCompiler::compileGLSLFile(const std::string& path, Shader::Stage stage,
                                                              const std::vector<std::string>& includeDirs,
                                                              bool optimize) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return CompileResult::error("Failed to open GLSL file: " + path);
    }

    std::ostringstream buffer;
    buffer << file.rdbuf();
    if (file.bad()) {
        return CompileResult::error("Failed to read GLSL file: " + path);
    }

    std::vector<std::string> effectiveIncludes = includeDirs;
    std::filesystem::path parentDir = std::filesystem::path(path).parent_path();
    if (!parentDir.empty()) {
        effectiveIncludes.insert(effectiveIncludes.begin(), parentDir.string());
    }

    return compileGLSL(buffer.str(), stage, path, effectiveIncludes, optimize);
}

bool ShaderCompiler::compileAndSave(const std::string& glslPath, const std::string& spirvPath, Shader::Stage stage,
                                    bool optimize) {
    CompileResult compiled = compileGLSLFile(glslPath, stage, {}, optimize);
    if (!compiled.success) {
        return false;
    }

    std::filesystem::path outPath(spirvPath);
    if (outPath.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(outPath.parent_path(), ec);
    }

    std::ofstream out(spirvPath, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        SPDLOG_ERROR("ShaderCompiler: Failed to open output SPIR-V file: {}", spirvPath);
        return false;
    }

    out.write(reinterpret_cast<const char*>(compiled.spirvCode.data()),
              static_cast<std::streamsize>(compiled.spirvCode.size() * sizeof(uint32_t)));
    if (!out) {
        SPDLOG_ERROR("ShaderCompiler: Failed to write output SPIR-V file: {}", spirvPath);
        return false;
    }

    SPDLOG_INFO("ShaderCompiler: Compiled '{}' -> '{}' ({} bytes)", glslPath, spirvPath,
                compiled.spirvCode.size() * sizeof(uint32_t));
    return true;
}

std::string ShaderCompiler::getStageDefinition(Shader::Stage stage) {
    switch (stage) {
    case Shader::Stage::Vertex: return "#define VERTEX_STAGE\n";
    case Shader::Stage::Fragment: return "#define FRAGMENT_STAGE\n";
    case Shader::Stage::Geometry: return "#define GEOMETRY_STAGE\n";
    case Shader::Stage::TessControl: return "#define TESS_CONTROL_STAGE\n";
    case Shader::Stage::TessEvaluation: return "#define TESS_EVALUATION_STAGE\n";
    case Shader::Stage::Compute: return "#define COMPUTE_STAGE\n";
    case Shader::Stage::Raygen: return "#define RAYGEN_STAGE\n";
    case Shader::Stage::Miss: return "#define MISS_STAGE\n";
    case Shader::Stage::ClosestHit: return "#define CLOSEST_HIT_STAGE\n";
    case Shader::Stage::AnyHit: return "#define ANY_HIT_STAGE\n";
    case Shader::Stage::Intersection: return "#define INTERSECTION_STAGE\n";
    default: return "";
    }
}

} // namespace usd_vk
