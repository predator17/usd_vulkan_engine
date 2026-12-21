#pragma once

#include <vulkan/vulkan.hpp>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace usd_vk {

class VulkanContext;

/**
 * @brief Shader class for managing Vulkan shader modules with live GLSL compilation & hot-reload
 *
 * Supports loading from pre-compiled SPIR-V files or compiling from GLSL source in-process via shaderc.
 * Tracks file modification time for safe hot-reload functionality.
 */
class Shader {
public:
    /**
     * @brief Shader stage types
     */
    enum class Stage {
        Vertex,
        Fragment,
        Geometry,
        TessControl,
        TessEvaluation,
        Compute
    };

    Shader() = default;
    ~Shader();

    // Non-copyable
    Shader(const Shader&) = delete;
    Shader& operator=(const Shader&) = delete;

    // Movable (destroys existing shader module before taking ownership)
    Shader(Shader&& other) noexcept;
    Shader& operator=(Shader&& other) noexcept;

    /**
     * @brief Load shader from pre-compiled SPIR-V file
     */
    bool loadFromSPIRV(VulkanContext& context, const std::string& path, Stage stage);

    /**
     * @brief Load and compile shader from GLSL source file via in-process shaderc
     */
    bool loadFromGLSL(VulkanContext& context, const std::string& path, Stage stage);

    /**
     * @brief Check if shader source file has been modified and hot-reload if needed
     * @return true if shader was reloaded
     */
    bool checkForReload(VulkanContext& context);

    /**
     * @brief Cleanup shader resources
     */
    void cleanup(VulkanContext& context);

    // Getters
    vk::ShaderModule getModule() const { return m_shaderModule; }
    Stage getStage() const { return m_stage; }
    const std::string& getPath() const { return m_path; }
    bool isInitialized() const { return m_initialized; }
    bool isGLSL() const { return m_isGLSL; }

    vk::ShaderStageFlagBits getVkStage() const;

    static const char* getStageExtension(Stage stage);
    static const char* getStageName(Stage stage);

    /**
     * @brief Resolve a shader path cleanly across executable dir, shaders/, build/shaders/, and src/shaders/
     */
    static std::string resolveShaderPath(const std::string& path);

private:
    bool createShaderModule(VulkanContext& context, const std::vector<uint32_t>& spirvCode,
                            vk::ShaderModule& outModule);
    bool loadSPIRVFile(const std::string& path, std::vector<uint32_t>& outCode);
    void updateLastWriteTime();
    void destroyModule();

    vk::Device m_device;
    vk::ShaderModule m_shaderModule;
    Stage m_stage = Stage::Vertex;
    std::string m_path;
    std::filesystem::file_time_type m_lastWriteTime{};
    bool m_initialized = false;
    bool m_isGLSL = false;
};

} // namespace usd_vk
