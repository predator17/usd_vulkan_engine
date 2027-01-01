#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>
#include <vulkan/vulkan.hpp>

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
        Compute,
        Raygen,
        Miss,
        ClosestHit,
        AnyHit,
        Intersection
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
    [[nodiscard]] bool loadFromSPIRV(VulkanContext& context, const std::string& path, Stage stage);

    /**
     * @brief Load and compile shader from GLSL source file via in-process shaderc
     */
    [[nodiscard]] bool loadFromGLSL(VulkanContext& context, const std::string& path, Stage stage);

    /**
     * @brief Check if shader source file has been modified and hot-reload if needed
     * @return true if shader was reloaded
     */
    [[nodiscard]] bool checkForReload(VulkanContext& context);

    /**
     * @brief Cleanup shader resources
     */
    void cleanup(VulkanContext& context);

    // Getters
    [[nodiscard]] vk::ShaderModule getModule() const noexcept { return m_shaderModule; }
    [[nodiscard]] Stage getStage() const noexcept { return m_stage; }
    [[nodiscard]] const std::string& getPath() const noexcept { return m_path; }
    [[nodiscard]] bool isInitialized() const noexcept { return m_initialized; }
    [[nodiscard]] bool isGLSL() const noexcept { return m_isGLSL; }

    [[nodiscard]] vk::ShaderStageFlagBits getVkStage() const;

    [[nodiscard]] static const char* getStageExtension(Stage stage);
    [[nodiscard]] static const char* getStageName(Stage stage);

    /**
     * @brief Resolve a shader path cleanly across executable dir, shaders/, build/shaders/, and src/shaders/
     */
    [[nodiscard]] static std::string resolveShaderPath(const std::string& path);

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
