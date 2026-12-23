#pragma once

#include <vulkan/vulkan.hpp>
#include <vector>

namespace usd_vk {

class VulkanContext;
class Shader;

struct PipelineConfig {
    vk::RenderPass renderPass;
    vk::Extent2D extent{0, 0};
    vk::VertexInputBindingDescription vertexBinding{};
    std::vector<vk::VertexInputAttributeDescription> vertexAttributes;
    vk::PolygonMode polygonMode = vk::PolygonMode::eFill;
    vk::CullModeFlags cullMode = vk::CullModeFlagBits::eBack;
    vk::FrontFace frontFace = vk::FrontFace::eCounterClockwise;
    bool depthTestEnable = true;
    bool depthWriteEnable = true;
};

class VulkanPipeline {
public:
    VulkanPipeline() = default;
    ~VulkanPipeline();

    // Non-copyable
    VulkanPipeline(const VulkanPipeline&) = delete;
    VulkanPipeline& operator=(const VulkanPipeline&) = delete;

    // Movable (destroys existing handles before taking ownership)
    VulkanPipeline(VulkanPipeline&& other) noexcept;
    VulkanPipeline& operator=(VulkanPipeline&& other) noexcept;

    // Shader integration - attach Shader objects (non-owning)
    bool attachVertexShader(VulkanContext& context, Shader& shader);
    bool attachFragmentShader(VulkanContext& context, Shader& shader);
    bool attachShader(VulkanContext& context, Shader& shader);

    // Legacy direct SPIR-V module creation
    bool createShaderModule(VulkanContext& context, const std::vector<uint32_t>& spirvCode);
    bool createVertexShaderModule(VulkanContext& context, const std::vector<uint32_t>& spirvCode);
    bool createFragmentShaderModule(VulkanContext& context, const std::vector<uint32_t>& spirvCode);

    bool createDescriptorSetLayout(VulkanContext& context,
                                   const std::vector<vk::DescriptorSetLayoutBinding>& bindings);
    bool createPipelineLayout(VulkanContext& context);
    bool createPipelineLayout(VulkanContext& context,
                              const std::vector<vk::PushConstantRange>& pushConstantRanges);
    bool createPipelineLayout(VulkanContext& context,
                              const std::vector<vk::DescriptorSetLayout>& externalSetLayouts,
                              const std::vector<vk::PushConstantRange>& pushConstantRanges);

    [[nodiscard]] bool createGraphicsPipeline(VulkanContext& context, const PipelineConfig& config);
    [[nodiscard]] bool rebuildGraphicsPipeline(VulkanContext& context, const PipelineConfig& config);

    [[nodiscard]] vk::Pipeline getPipeline() const noexcept { return m_pipeline; }
    [[nodiscard]] vk::PipelineLayout getPipelineLayout() const noexcept { return m_pipelineLayout; }
    [[nodiscard]] vk::DescriptorSetLayout getDescriptorSetLayout() const noexcept { return m_descriptorSetLayout; }
    [[nodiscard]] vk::ShaderModule getVertexShaderModule() const;
    [[nodiscard]] vk::ShaderModule getFragmentShaderModule() const;

    // Check for hot-reload and safely rebuild pipeline after waiting idle
    [[nodiscard]] bool checkForShaderReload(VulkanContext& context, const PipelineConfig& config);

    void cleanup(VulkanContext& context);

private:
    void destroyResources(vk::Device device);

    vk::Device m_device;

    // Shader references (non-owning)
    Shader* m_vertexShader = nullptr;
    Shader* m_fragmentShader = nullptr;

    // Legacy owned shader modules
    vk::ShaderModule m_vertexShaderModule;
    vk::ShaderModule m_fragmentShaderModule;

    vk::DescriptorSetLayout m_descriptorSetLayout;
    vk::PipelineLayout m_pipelineLayout;
    vk::Pipeline m_pipeline;

    bool m_hasVertexShader = false;
    bool m_hasFragmentShader = false;
    bool m_hasDescriptorSetLayout = false;
    bool m_hasPipelineLayout = false;
    bool m_hasPipeline = false;
    bool m_usesShaderObjects = false;
};

} // namespace usd_vk
