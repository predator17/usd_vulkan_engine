#include "vulkan_pipeline.hpp"
#include "vulkan_context.hpp"
#include "shader.hpp"

#include <spdlog/spdlog.h>
#include <array>
#include <utility>

namespace usd_vk {

VulkanPipeline::~VulkanPipeline() {
    if (m_device) {
        destroyResources(m_device);
        m_device = vk::Device();
    }
}

VulkanPipeline::VulkanPipeline(VulkanPipeline&& other) noexcept
    : m_device(std::exchange(other.m_device, vk::Device()))
    , m_vertexShader(std::exchange(other.m_vertexShader, nullptr))
    , m_fragmentShader(std::exchange(other.m_fragmentShader, nullptr))
    , m_vertexShaderModule(std::exchange(other.m_vertexShaderModule, vk::ShaderModule()))
    , m_fragmentShaderModule(std::exchange(other.m_fragmentShaderModule, vk::ShaderModule()))
    , m_descriptorSetLayout(std::exchange(other.m_descriptorSetLayout, vk::DescriptorSetLayout()))
    , m_pipelineLayout(std::exchange(other.m_pipelineLayout, vk::PipelineLayout()))
    , m_pipeline(std::exchange(other.m_pipeline, vk::Pipeline()))
    , m_hasVertexShader(std::exchange(other.m_hasVertexShader, false))
    , m_hasFragmentShader(std::exchange(other.m_hasFragmentShader, false))
    , m_hasDescriptorSetLayout(std::exchange(other.m_hasDescriptorSetLayout, false))
    , m_hasPipelineLayout(std::exchange(other.m_hasPipelineLayout, false))
    , m_hasPipeline(std::exchange(other.m_hasPipeline, false))
    , m_usesShaderObjects(std::exchange(other.m_usesShaderObjects, false))
{}

VulkanPipeline& VulkanPipeline::operator=(VulkanPipeline&& other) noexcept {
    if (this != &other) {
        if (m_device) {
            destroyResources(m_device);
        }

        m_device = std::exchange(other.m_device, vk::Device());
        m_vertexShader = std::exchange(other.m_vertexShader, nullptr);
        m_fragmentShader = std::exchange(other.m_fragmentShader, nullptr);
        m_vertexShaderModule = std::exchange(other.m_vertexShaderModule, vk::ShaderModule());
        m_fragmentShaderModule = std::exchange(other.m_fragmentShaderModule, vk::ShaderModule());
        m_descriptorSetLayout = std::exchange(other.m_descriptorSetLayout, vk::DescriptorSetLayout());
        m_pipelineLayout = std::exchange(other.m_pipelineLayout, vk::PipelineLayout());
        m_pipeline = std::exchange(other.m_pipeline, vk::Pipeline());
        m_hasVertexShader = std::exchange(other.m_hasVertexShader, false);
        m_hasFragmentShader = std::exchange(other.m_hasFragmentShader, false);
        m_hasDescriptorSetLayout = std::exchange(other.m_hasDescriptorSetLayout, false);
        m_hasPipelineLayout = std::exchange(other.m_hasPipelineLayout, false);
        m_hasPipeline = std::exchange(other.m_hasPipeline, false);
        m_usesShaderObjects = std::exchange(other.m_usesShaderObjects, false);
    }
    return *this;
}

bool VulkanPipeline::attachVertexShader(VulkanContext& context, Shader& shader) {
    if (!shader.isInitialized() || shader.getStage() != Shader::Stage::Vertex) {
        SPDLOG_ERROR("VulkanPipeline: Invalid vertex shader");
        return false;
    }
    if (!m_usesShaderObjects && (m_hasVertexShader || m_hasFragmentShader)) {
        SPDLOG_ERROR("VulkanPipeline: Cannot mix Shader objects with legacy SPIR-V modules");
        return false;
    }
    m_device = context.getDevice();
    m_vertexShader = &shader;
    m_hasVertexShader = true;
    m_usesShaderObjects = true;
    return true;
}

bool VulkanPipeline::attachFragmentShader(VulkanContext& context, Shader& shader) {
    if (!shader.isInitialized() || shader.getStage() != Shader::Stage::Fragment) {
        SPDLOG_ERROR("VulkanPipeline: Invalid fragment shader");
        return false;
    }
    if (!m_usesShaderObjects && (m_hasVertexShader || m_hasFragmentShader)) {
        SPDLOG_ERROR("VulkanPipeline: Cannot mix Shader objects with legacy SPIR-V modules");
        return false;
    }
    m_device = context.getDevice();
    m_fragmentShader = &shader;
    m_hasFragmentShader = true;
    m_usesShaderObjects = true;
    return true;
}

bool VulkanPipeline::attachShader(VulkanContext& context, Shader& shader) {
    if (!shader.isInitialized()) {
        SPDLOG_ERROR("VulkanPipeline: Shader not initialized");
        return false;
    }

    switch (shader.getStage()) {
        case Shader::Stage::Vertex:
            return attachVertexShader(context, shader);
        case Shader::Stage::Fragment:
            return attachFragmentShader(context, shader);
        default:
            SPDLOG_ERROR("VulkanPipeline: Unsupported shader stage for graphics pipeline");
            return false;
    }
}

vk::ShaderModule VulkanPipeline::getVertexShaderModule() const {
    if (m_usesShaderObjects && m_vertexShader) {
        return m_vertexShader->getModule();
    }
    return m_vertexShaderModule;
}

vk::ShaderModule VulkanPipeline::getFragmentShaderModule() const {
    if (m_usesShaderObjects && m_fragmentShader) {
        return m_fragmentShader->getModule();
    }
    return m_fragmentShaderModule;
}

bool VulkanPipeline::rebuildGraphicsPipeline(VulkanContext& context, const PipelineConfig& config) {
    if (!m_hasVertexShader || !m_hasFragmentShader || !m_hasPipelineLayout) {
        return false;
    }

    context.waitIdle();

    vk::Device device = context.getDevice();
    if (m_pipeline && device) {
        device.destroyPipeline(m_pipeline);
        m_pipeline = vk::Pipeline();
        m_hasPipeline = false;
    }

    return createGraphicsPipeline(context, config);
}

bool VulkanPipeline::checkForShaderReload(VulkanContext& context, const PipelineConfig& config) {
    if (!m_usesShaderObjects || !m_hasPipeline) {
        return false;
    }

    bool reloaded = false;
    if (m_vertexShader && m_vertexShader->checkForReload(context)) {
        reloaded = true;
    }
    if (m_fragmentShader && m_fragmentShader->checkForReload(context)) {
        reloaded = true;
    }

    if (reloaded) {
        SPDLOG_INFO("VulkanPipeline: Shaders reloaded, rebuilding graphics pipeline");
        return rebuildGraphicsPipeline(context, config);
    }

    return false;
}

bool VulkanPipeline::createVertexShaderModule(VulkanContext& context,
                                              const std::vector<uint32_t>& spirvCode) {
    if (spirvCode.empty() || m_hasVertexShader || m_usesShaderObjects) {
        return false;
    }

    vk::Device device = context.getDevice();
    if (!device) {
        return false;
    }

    vk::ShaderModuleCreateInfo createInfo{};
    createInfo.setCodeSize(spirvCode.size() * sizeof(uint32_t));
    createInfo.setPCode(spirvCode.data());

    vk::Result result = device.createShaderModule(&createInfo, nullptr, &m_vertexShaderModule);
    if (result == vk::Result::eSuccess) {
        m_device = device;
        m_hasVertexShader = true;
        return true;
    }
    return false;
}

bool VulkanPipeline::createFragmentShaderModule(VulkanContext& context,
                                                const std::vector<uint32_t>& spirvCode) {
    if (spirvCode.empty() || m_hasFragmentShader || m_usesShaderObjects) {
        return false;
    }

    vk::Device device = context.getDevice();
    if (!device) {
        return false;
    }

    vk::ShaderModuleCreateInfo createInfo{};
    createInfo.setCodeSize(spirvCode.size() * sizeof(uint32_t));
    createInfo.setPCode(spirvCode.data());

    vk::Result result = device.createShaderModule(&createInfo, nullptr, &m_fragmentShaderModule);
    if (result == vk::Result::eSuccess) {
        m_device = device;
        m_hasFragmentShader = true;
        return true;
    }
    return false;
}

bool VulkanPipeline::createShaderModule(VulkanContext& context,
                                        const std::vector<uint32_t>& spirvCode) {
    return createVertexShaderModule(context, spirvCode);
}

bool VulkanPipeline::createDescriptorSetLayout(
    VulkanContext& context,
    const std::vector<vk::DescriptorSetLayoutBinding>& bindings)
{
    if (bindings.empty() || m_hasDescriptorSetLayout) {
        return false;
    }

    vk::Device device = context.getDevice();
    if (!device) {
        return false;
    }

    vk::DescriptorSetLayoutCreateInfo createInfo{};
    createInfo.setBindingCount(static_cast<uint32_t>(bindings.size()));
    createInfo.setPBindings(bindings.data());

    vk::Result result = device.createDescriptorSetLayout(&createInfo, nullptr, &m_descriptorSetLayout);
    if (result == vk::Result::eSuccess) {
        m_device = device;
        m_hasDescriptorSetLayout = true;
        return true;
    }
    return false;
}

bool VulkanPipeline::createPipelineLayout(VulkanContext& context) {
    return createPipelineLayout(context, std::vector<vk::PushConstantRange>{});
}

bool VulkanPipeline::createPipelineLayout(
    VulkanContext& context,
    const std::vector<vk::PushConstantRange>& pushConstantRanges)
{
    std::vector<vk::DescriptorSetLayout> setLayouts;
    if (m_hasDescriptorSetLayout && m_descriptorSetLayout) {
        setLayouts.push_back(m_descriptorSetLayout);
    }
    return createPipelineLayout(context, setLayouts, pushConstantRanges);
}

bool VulkanPipeline::createPipelineLayout(
    VulkanContext& context,
    const std::vector<vk::DescriptorSetLayout>& externalSetLayouts,
    const std::vector<vk::PushConstantRange>& pushConstantRanges)
{
    if (m_hasPipelineLayout) {
        return false;
    }

    vk::Device device = context.getDevice();
    if (!device) {
        return false;
    }

    vk::PipelineLayoutCreateInfo createInfo{};
    if (!externalSetLayouts.empty()) {
        createInfo.setSetLayoutCount(static_cast<uint32_t>(externalSetLayouts.size()));
        createInfo.setPSetLayouts(externalSetLayouts.data());
    }
    if (!pushConstantRanges.empty()) {
        createInfo.setPushConstantRangeCount(static_cast<uint32_t>(pushConstantRanges.size()));
        createInfo.setPPushConstantRanges(pushConstantRanges.data());
    }

    vk::Result result = device.createPipelineLayout(&createInfo, nullptr, &m_pipelineLayout);
    if (result == vk::Result::eSuccess) {
        m_device = device;
        m_hasPipelineLayout = true;
        return true;
    }
    SPDLOG_ERROR("VulkanPipeline: createPipelineLayout failed: {}", vk::to_string(result));
    return false;
}

bool VulkanPipeline::createGraphicsPipeline(VulkanContext& context, const PipelineConfig& config) {
    if (m_hasPipeline) {
        return false;
    }
    if (!m_hasVertexShader || !m_hasFragmentShader || !m_hasPipelineLayout || !config.renderPass) {
        return false;
    }

    vk::Device device = context.getDevice();
    if (!device) {
        return false;
    }

    vk::ShaderModule vertModule = getVertexShaderModule();
    vk::ShaderModule fragModule = getFragmentShaderModule();
    if (!vertModule || !fragModule) {
        SPDLOG_ERROR("VulkanPipeline: Invalid shader modules");
        return false;
    }

    vk::PipelineShaderStageCreateInfo vertexInfo{};
    vertexInfo.setStage(vk::ShaderStageFlagBits::eVertex);
    vertexInfo.setModule(vertModule);
    vertexInfo.setPName("main");

    vk::PipelineShaderStageCreateInfo fragmentInfo{};
    fragmentInfo.setStage(vk::ShaderStageFlagBits::eFragment);
    fragmentInfo.setModule(fragModule);
    fragmentInfo.setPName("main");

    std::array<vk::PipelineShaderStageCreateInfo, 2> shaderStages = {vertexInfo, fragmentInfo};

    vk::PipelineVertexInputStateCreateInfo vertexInputInfo{};
    if (!config.vertexAttributes.empty() || config.vertexBinding.stride > 0) {
        vertexInputInfo.setVertexBindingDescriptionCount(1);
        vertexInputInfo.setPVertexBindingDescriptions(&config.vertexBinding);
        vertexInputInfo.setVertexAttributeDescriptionCount(static_cast<uint32_t>(config.vertexAttributes.size()));
        vertexInputInfo.setPVertexAttributeDescriptions(
            config.vertexAttributes.empty() ? nullptr : config.vertexAttributes.data()
        );
    }

    vk::PipelineInputAssemblyStateCreateInfo inputAssembly{};
    inputAssembly.setTopology(vk::PrimitiveTopology::eTriangleList);
    inputAssembly.setPrimitiveRestartEnable(VK_FALSE);

    // Dynamic viewport and scissor state (100% spec-compliant with cmdBuffer.setViewport/setScissor)
    std::array<vk::DynamicState, 2> dynamicStates = {
        vk::DynamicState::eViewport,
        vk::DynamicState::eScissor
    };

    vk::PipelineDynamicStateCreateInfo dynamicState{};
    dynamicState.setDynamicStateCount(static_cast<uint32_t>(dynamicStates.size()));
    dynamicState.setPDynamicStates(dynamicStates.data());

    vk::PipelineViewportStateCreateInfo viewportState{};
    viewportState.setViewportCount(1);
    viewportState.setPViewports(nullptr);
    viewportState.setScissorCount(1);
    viewportState.setPScissors(nullptr);

    vk::PolygonMode effectivePolygonMode = config.polygonMode;
    if (effectivePolygonMode != vk::PolygonMode::eFill && !context.supportsFillModeNonSolid()) {
        SPDLOG_WARN("VulkanPipeline: GPU does not support fillModeNonSolid; falling back to eFill");
        effectivePolygonMode = vk::PolygonMode::eFill;
    }

    vk::PipelineRasterizationStateCreateInfo rasterizer{};
    rasterizer.setDepthClampEnable(VK_FALSE);
    rasterizer.setRasterizerDiscardEnable(VK_FALSE);
    rasterizer.setPolygonMode(effectivePolygonMode);
    rasterizer.setLineWidth(1.0f);
    rasterizer.setCullMode(config.cullMode);
    rasterizer.setFrontFace(config.frontFace);
    rasterizer.setDepthBiasEnable(VK_FALSE);

    vk::PipelineMultisampleStateCreateInfo multisampling{};
    multisampling.setSampleShadingEnable(VK_FALSE);
    multisampling.setRasterizationSamples(vk::SampleCountFlagBits::e1);

    vk::PipelineDepthStencilStateCreateInfo depthStencil{};
    depthStencil.setDepthTestEnable(config.depthTestEnable ? VK_TRUE : VK_FALSE);
    depthStencil.setDepthWriteEnable(config.depthWriteEnable ? VK_TRUE : VK_FALSE);
    depthStencil.setDepthCompareOp(vk::CompareOp::eLessOrEqual);
    depthStencil.setDepthBoundsTestEnable(VK_FALSE);
    depthStencil.setStencilTestEnable(VK_FALSE);

    vk::PipelineColorBlendAttachmentState colorBlendAttachment{};
    colorBlendAttachment.setColorWriteMask(
        vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
        vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA
    );
    colorBlendAttachment.setBlendEnable(VK_FALSE);

    vk::PipelineColorBlendStateCreateInfo colorBlending{};
    colorBlending.setLogicOpEnable(VK_FALSE);
    colorBlending.setAttachmentCount(1);
    colorBlending.setPAttachments(&colorBlendAttachment);

    vk::GraphicsPipelineCreateInfo pipelineInfo{};
    pipelineInfo.setStageCount(static_cast<uint32_t>(shaderStages.size()));
    pipelineInfo.setPStages(shaderStages.data());
    pipelineInfo.setPVertexInputState(&vertexInputInfo);
    pipelineInfo.setPInputAssemblyState(&inputAssembly);
    pipelineInfo.setPViewportState(&viewportState);
    pipelineInfo.setPRasterizationState(&rasterizer);
    pipelineInfo.setPMultisampleState(&multisampling);
    pipelineInfo.setPDepthStencilState(&depthStencil);
    pipelineInfo.setPColorBlendState(&colorBlending);
    pipelineInfo.setPDynamicState(&dynamicState);
    pipelineInfo.setLayout(m_pipelineLayout);
    pipelineInfo.setRenderPass(config.renderPass);
    pipelineInfo.setSubpass(0);

    try {
        auto [result, createdPipeline] = device.createGraphicsPipeline(nullptr, pipelineInfo);
        if (result == vk::Result::eSuccess) {
            m_device = device;
            m_pipeline = createdPipeline;
            m_hasPipeline = true;
            return true;
        }
        SPDLOG_ERROR("VulkanPipeline: createGraphicsPipeline returned {}", vk::to_string(result));
    } catch (const vk::SystemError& e) {
        SPDLOG_ERROR("VulkanPipeline: createGraphicsPipeline threw: {}", e.what());
    }

    return false;
}

void VulkanPipeline::destroyResources(vk::Device device) {
    if (device) {
        if (m_pipeline) {
            device.destroyPipeline(m_pipeline);
        }
        if (m_pipelineLayout) {
            device.destroyPipelineLayout(m_pipelineLayout);
        }
        if (m_descriptorSetLayout) {
            device.destroyDescriptorSetLayout(m_descriptorSetLayout);
        }
        if (m_vertexShaderModule) {
            device.destroyShaderModule(m_vertexShaderModule);
        }
        if (m_fragmentShaderModule) {
            device.destroyShaderModule(m_fragmentShaderModule);
        }
    }

    m_pipeline = vk::Pipeline();
    m_pipelineLayout = vk::PipelineLayout();
    m_descriptorSetLayout = vk::DescriptorSetLayout();
    m_vertexShaderModule = vk::ShaderModule();
    m_fragmentShaderModule = vk::ShaderModule();
    m_vertexShader = nullptr;
    m_fragmentShader = nullptr;
    m_hasVertexShader = false;
    m_hasFragmentShader = false;
    m_hasDescriptorSetLayout = false;
    m_hasPipelineLayout = false;
    m_hasPipeline = false;
    m_usesShaderObjects = false;
}

void VulkanPipeline::cleanup(VulkanContext& context) {
    vk::Device device = context.getDevice() ? context.getDevice() : m_device;
    destroyResources(device);
    m_device = vk::Device();
}

} // namespace usd_vk
