#include <catch2/catch_all.hpp>
#include <test_common.hpp>
#include <render/vulkan_context.hpp>
#include <render/vulkan_pipeline.hpp>
#include <render/vulkan_swapchain.hpp>
#include <render/shader.hpp>
#include <render/shader_compiler.hpp>
#include "glfw_test_fixture.hpp"

#include <glm/glm.hpp>
#include <array>
#include <vector>

using usd_vk::PipelineConfig;
using usd_vk::Shader;
using usd_vk::ShaderCompiler;
using usd_vk::VulkanContext;
using usd_vk::VulkanPipeline;

namespace {

constexpr const char* kMinimalVertGLSL = R"(
#version 450
layout(location = 0) in vec3 inPos;
void main() {
    gl_Position = vec4(inPos, 1.0);
}
)";

constexpr const char* kMinimalFragGLSL = R"(
#version 450
layout(location = 0) out vec4 outColor;
void main() {
    outColor = vec4(0.2, 0.6, 0.9, 1.0);
}
)";

PipelineConfig makeBasicPipelineConfig(VulkanContext& context, vk::PolygonMode mode) {
    struct TestVertex {
        glm::vec3 pos;
        glm::vec3 color;
        glm::vec3 normal;
    };

    PipelineConfig cfg{};
    cfg.renderPass = context.getSwapchain().getRenderPass();
    cfg.extent = context.getSwapchain().getExtent();
    cfg.vertexBinding = vk::VertexInputBindingDescription(0, sizeof(TestVertex), vk::VertexInputRate::eVertex);
    cfg.vertexAttributes = {
        vk::VertexInputAttributeDescription(0, 0, vk::Format::eR32G32B32Sfloat, offsetof(TestVertex, pos)),
        vk::VertexInputAttributeDescription(1, 0, vk::Format::eR32G32B32Sfloat, offsetof(TestVertex, color)),
        vk::VertexInputAttributeDescription(2, 0, vk::Format::eR32G32B32Sfloat, offsetof(TestVertex, normal))
    };
    cfg.polygonMode = mode;
    return cfg;
}

} // namespace

TEST_CASE("VulkanPipeline: Default construction", "[render][vulkan][pipeline]") {
    VulkanPipeline pipeline;

    REQUIRE(pipeline.getVertexShaderModule() == vk::ShaderModule());
    REQUIRE(pipeline.getFragmentShaderModule() == vk::ShaderModule());
    REQUIRE(pipeline.getPipeline() == vk::Pipeline());
    REQUIRE(pipeline.getPipelineLayout() == vk::PipelineLayout());
    REQUIRE(pipeline.getDescriptorSetLayout() == vk::DescriptorSetLayout());
}

TEST_CASE("VulkanPipeline: Legacy SPIR-V module creation and pipeline build",
          "[render][vulkan][pipeline][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    auto vertSpv = ShaderCompiler::compileGLSL(kMinimalVertGLSL, Shader::Stage::Vertex, "min.vert");
    auto fragSpv = ShaderCompiler::compileGLSL(kMinimalFragGLSL, Shader::Stage::Fragment, "min.frag");
    REQUIRE(vertSpv.success);
    REQUIRE(fragSpv.success);

    VulkanPipeline pipeline;
    REQUIRE(pipeline.createVertexShaderModule(fx.context, vertSpv.spirvCode));
    REQUIRE(pipeline.getVertexShaderModule() != vk::ShaderModule());
    // Double creation guard
    REQUIRE_FALSE(pipeline.createVertexShaderModule(fx.context, vertSpv.spirvCode));

    REQUIRE(pipeline.createFragmentShaderModule(fx.context, fragSpv.spirvCode));
    REQUIRE(pipeline.getFragmentShaderModule() != vk::ShaderModule());

    REQUIRE(pipeline.createPipelineLayout(fx.context));
    REQUIRE(pipeline.getPipelineLayout() != vk::PipelineLayout());

    PipelineConfig cfg{};
    cfg.renderPass = fx.context.getSwapchain().getRenderPass();
    cfg.extent = fx.context.getSwapchain().getExtent();
    cfg.vertexBinding = vk::VertexInputBindingDescription(0, sizeof(glm::vec3), vk::VertexInputRate::eVertex);
    cfg.vertexAttributes = {
        vk::VertexInputAttributeDescription(0, 0, vk::Format::eR32G32B32Sfloat, 0)
    };

    REQUIRE(pipeline.createGraphicsPipeline(fx.context, cfg));
    REQUIRE(pipeline.getPipeline() != vk::Pipeline());

    // Rebuild graphics pipeline safely
    REQUIRE(pipeline.rebuildGraphicsPipeline(fx.context, cfg));
    REQUIRE(pipeline.getPipeline() != vk::Pipeline());

    pipeline.cleanup(fx.context);
    REQUIRE(pipeline.getPipeline() == vk::Pipeline());
    REQUIRE(pipeline.getVertexShaderModule() == vk::ShaderModule());
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("VulkanPipeline: Descriptor set layouts and push constant layouts",
          "[render][vulkan][pipeline][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    VulkanPipeline pipeline;

    vk::DescriptorSetLayoutBinding uboBinding{};
    uboBinding.setBinding(0)
              .setDescriptorType(vk::DescriptorType::eUniformBuffer)
              .setDescriptorCount(1)
              .setStageFlags(vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment);

    REQUIRE(pipeline.createDescriptorSetLayout(fx.context, {uboBinding}));
    REQUIRE(pipeline.getDescriptorSetLayout() != vk::DescriptorSetLayout());
    REQUIRE_FALSE(pipeline.createDescriptorSetLayout(fx.context, {uboBinding}));

    vk::PushConstantRange pushRange{};
    pushRange.setStageFlags(vk::ShaderStageFlagBits::eVertex)
             .setOffset(0)
             .setSize(sizeof(glm::mat4));

    REQUIRE(pipeline.createPipelineLayout(fx.context, {pushRange}));
    REQUIRE(pipeline.getPipelineLayout() != vk::PipelineLayout());

    pipeline.cleanup(fx.context);
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("VulkanPipeline: Shader object integration with basic.vert and basic.frag (solid + wireframe)",
          "[render][vulkan][pipeline][shader][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    Shader vertShader;
    Shader fragShader;

    SECTION("Reject uninitialized shaders") {
        VulkanPipeline pipeline;
        REQUIRE_FALSE(pipeline.attachVertexShader(fx.context, vertShader));
        REQUIRE_FALSE(pipeline.attachFragmentShader(fx.context, fragShader));
    }

    SECTION("Build fill and wireframe pipelines from GLSL basic shaders with 64B push constants + UBO") {
        REQUIRE(vertShader.loadFromGLSL(fx.context, "src/shaders/basic.vert", Shader::Stage::Vertex));
        REQUIRE(fragShader.loadFromGLSL(fx.context, "src/shaders/basic.frag", Shader::Stage::Fragment));

        // Wrong stage attachment must fail
        VulkanPipeline wrongStage;
        REQUIRE_FALSE(wrongStage.attachVertexShader(fx.context, fragShader));
        REQUIRE_FALSE(wrongStage.attachFragmentShader(fx.context, vertShader));

        // Solid fill pipeline matching basic.vert / basic.frag layout
        VulkanPipeline fillPipeline;
        REQUIRE(fillPipeline.attachShader(fx.context, vertShader));
        REQUIRE(fillPipeline.attachShader(fx.context, fragShader));

        // Legacy creation rejected when stage already taken by Shader object
        auto dummySpv = ShaderCompiler::compileGLSL(kMinimalVertGLSL, Shader::Stage::Vertex);
        REQUIRE(dummySpv.success);
        REQUIRE_FALSE(fillPipeline.createVertexShaderModule(fx.context, dummySpv.spirvCode));

        vk::DescriptorSetLayoutBinding uboBinding{};
        uboBinding.setBinding(0)
                  .setDescriptorType(vk::DescriptorType::eUniformBuffer)
                  .setDescriptorCount(1)
                  .setStageFlags(vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment);
        REQUIRE(fillPipeline.createDescriptorSetLayout(fx.context, {uboBinding}));

        vk::PushConstantRange pushRange{vk::ShaderStageFlagBits::eVertex, 0, sizeof(glm::mat4)};
        REQUIRE(fillPipeline.createPipelineLayout(fx.context, {pushRange}));

        PipelineConfig fillCfg = makeBasicPipelineConfig(fx.context, vk::PolygonMode::eFill);
        REQUIRE(fillPipeline.createGraphicsPipeline(fx.context, fillCfg));
        REQUIRE(fillPipeline.getPipeline() != vk::Pipeline());

        // Wireframe pipeline (uses fillModeNonSolid when enabled on device)
        VulkanPipeline wirePipeline;
        REQUIRE(wirePipeline.attachVertexShader(fx.context, vertShader));
        REQUIRE(wirePipeline.attachFragmentShader(fx.context, fragShader));
        REQUIRE(wirePipeline.createDescriptorSetLayout(fx.context, {uboBinding}));
        REQUIRE(wirePipeline.createPipelineLayout(fx.context, {pushRange}));

        PipelineConfig wireCfg = makeBasicPipelineConfig(fx.context, vk::PolygonMode::eLine);
        REQUIRE(wirePipeline.createGraphicsPipeline(fx.context, wireCfg));
        REQUIRE(wirePipeline.getPipeline() != vk::Pipeline());

        // Move semantics
        VulkanPipeline moved(std::move(fillPipeline));
        REQUIRE(moved.getPipeline() != vk::Pipeline());
        REQUIRE(fillPipeline.getPipeline() == vk::Pipeline());

        moved.cleanup(fx.context);
        wirePipeline.cleanup(fx.context);
        vertShader.cleanup(fx.context);
        fragShader.cleanup(fx.context);
    }

    REQUIRE(fx.context.getValidationErrorCount() == 0);
}
