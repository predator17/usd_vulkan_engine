#pragma once

#include "shader.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace usd_vk {

/**
 * @brief In-process GLSL-to-SPIR-V shader compiler powered by libshaderc
 *
 * Targets Vulkan 1.3 / SPIR-V 1.6 (supporting GLSL #version 450/460, ray_query,
 * descriptor indexing, and MaterialXGenGlsl Vulkan output) with full #include
 * callback resolution and zero shell invocation.
 */
class ShaderCompiler {
public:
    struct CompileResult {
        bool success = false;
        std::string errorMessage;
        std::vector<uint32_t> spirvCode;

        static CompileResult ok(std::vector<uint32_t> code) {
            return {true, {}, std::move(code)};
        }

        static CompileResult error(std::string msg) {
            return {false, std::move(msg), {}};
        }
    };

    /**
     * @brief Compile GLSL source code in-memory to Vulkan 1.3 / SPIR-V 1.6
     */
    [[nodiscard]] static CompileResult compileGLSL(const std::string& glslCode,
                                                   Shader::Stage stage,
                                                   const std::string& sourceName = "inline_shader",
                                                   const std::vector<std::string>& includeDirs = {},
                                                   bool optimize = false);

    /**
     * @brief Compile GLSL file on disk to SPIR-V
     */
    [[nodiscard]] static CompileResult compileGLSLFile(const std::string& path,
                                                       Shader::Stage stage,
                                                       const std::vector<std::string>& includeDirs = {},
                                                       bool optimize = false);

    /**
     * @brief Compile GLSL file and write SPIR-V binary directly to disk
     */
    [[nodiscard]] static bool compileAndSave(const std::string& glslPath,
                                             const std::string& spirvPath,
                                             Shader::Stage stage,
                                             bool optimize = true);

    /**
     * @brief Check if the in-process shaderc compiler is available
     */
    [[nodiscard]] static bool isCompilerAvailable();

    /**
     * @brief Get GLSL preprocessor definition for a shader stage
     */
    [[nodiscard]] static std::string getStageDefinition(Shader::Stage stage);
};

} // namespace usd_vk
