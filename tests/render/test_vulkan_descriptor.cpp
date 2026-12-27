#include "glfw_test_fixture.hpp"
#include <catch2/catch_all.hpp>
#include <render/vulkan_buffer.hpp>
#include <render/vulkan_context.hpp>
#include <render/vulkan_descriptor.hpp>

#include <vector>

using usd_vk::UniformBuffer;
using usd_vk::VulkanContext;
using usd_vk::VulkanDescriptor;

TEST_CASE("VulkanDescriptor: Default construction", "[render][vulkan][descriptor]") {
    VulkanDescriptor descriptor;

    REQUIRE(descriptor.getDescriptorPool() == vk::DescriptorPool());
    REQUIRE(descriptor.getDescriptorSetLayout() == vk::DescriptorSetLayout());
    REQUIRE(descriptor.getDescriptorSet() == vk::DescriptorSet());
}

TEST_CASE("VulkanDescriptor: Pool creation and double-creation guard", "[render][vulkan][descriptor][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    VulkanDescriptor descriptor;
    std::vector<vk::DescriptorPoolSize> poolSizes = {{vk::DescriptorType::eUniformBuffer, 16},
                                                     {vk::DescriptorType::eCombinedImageSampler, 16}};

    REQUIRE(descriptor.createDescriptorPool(fx.context, poolSizes, 8));
    REQUIRE(descriptor.getDescriptorPool() != vk::DescriptorPool());

    // Second creation must fail
    REQUIRE_FALSE(descriptor.createDescriptorPool(fx.context, poolSizes, 8));

    descriptor.cleanup(fx.context);
    REQUIRE(descriptor.getDescriptorPool() == vk::DescriptorPool());
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("VulkanDescriptor: Layout, allocation, and UBO update", "[render][vulkan][descriptor][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    VulkanDescriptor descriptor;
    UniformBuffer ubo;

    std::vector<vk::DescriptorPoolSize> poolSizes = {{vk::DescriptorType::eUniformBuffer, 4}};
    REQUIRE(descriptor.createDescriptorPool(fx.context, poolSizes, 4));

    vk::DescriptorSetLayoutBinding binding{};
    binding.setBinding(0);
    binding.setDescriptorType(vk::DescriptorType::eUniformBuffer);
    binding.setDescriptorCount(1);
    binding.setStageFlags(vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment);

    REQUIRE(descriptor.createDescriptorSetLayout(fx.context, {binding}));
    REQUIRE(descriptor.getDescriptorSetLayout() != vk::DescriptorSetLayout());

    REQUIRE(descriptor.allocateDescriptorSet(fx.context));
    REQUIRE(descriptor.getDescriptorSet() != vk::DescriptorSet());

    // Double allocation must fail
    REQUIRE_FALSE(descriptor.allocateDescriptorSet(fx.context));

    REQUIRE(ubo.create(fx.context, 256));
    REQUIRE(descriptor.updateUniformBuffer(fx.context, 0, ubo.getBuffer(), 0, 256));

    descriptor.cleanup(fx.context);
    ubo.cleanup(fx.context);
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("VulkanDescriptor: Descriptor types, arrays, empty inputs, and move semantics",
          "[render][vulkan][descriptor][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    SECTION("Empty pool sizes and bindings rejected") {
        VulkanDescriptor d;
        REQUIRE_FALSE(d.createDescriptorPool(fx.context, {}, 4));
        REQUIRE_FALSE(d.createDescriptorSetLayout(fx.context, {}));
        REQUIRE_NOTHROW(d.cleanup(fx.context));
    }

    SECTION("Storage buffer and combined image sampler array layouts") {
        VulkanDescriptor d;
        std::vector<vk::DescriptorPoolSize> poolSizes = {{vk::DescriptorType::eStorageBuffer, 8},
                                                         {vk::DescriptorType::eCombinedImageSampler, 32}};
        REQUIRE(d.createDescriptorPool(fx.context, poolSizes, 4));

        vk::DescriptorSetLayoutBinding b0{};
        b0.setBinding(0)
            .setDescriptorType(vk::DescriptorType::eStorageBuffer)
            .setDescriptorCount(1)
            .setStageFlags(vk::ShaderStageFlagBits::eCompute | vk::ShaderStageFlagBits::eFragment);

        vk::DescriptorSetLayoutBinding b1{};
        b1.setBinding(1)
            .setDescriptorType(vk::DescriptorType::eCombinedImageSampler)
            .setDescriptorCount(16)
            .setStageFlags(vk::ShaderStageFlagBits::eFragment);

        REQUIRE(d.createDescriptorSetLayout(fx.context, {b0, b1}));
        REQUIRE(d.allocateDescriptorSet(fx.context));
        d.cleanup(fx.context);
    }

    SECTION("Move semantics transfer descriptor ownership cleanly") {
        VulkanDescriptor d1;
        REQUIRE(d1.createDescriptorPool(fx.context, {{vk::DescriptorType::eUniformBuffer, 4}}, 2));
        vk::DescriptorPool poolHandle = d1.getDescriptorPool();

        VulkanDescriptor d2(std::move(d1));
        REQUIRE(d2.getDescriptorPool() == poolHandle);
        REQUIRE(d1.getDescriptorPool() == vk::DescriptorPool());

        VulkanDescriptor d3;
        REQUIRE(d3.createDescriptorPool(fx.context, {{vk::DescriptorType::eUniformBuffer, 2}}, 1));
        d3 = std::move(d2);
        REQUIRE(d3.getDescriptorPool() == poolHandle);
        REQUIRE(d2.getDescriptorPool() == vk::DescriptorPool());

        d3.cleanup(fx.context);
    }

    REQUIRE(fx.context.getValidationErrorCount() == 0);
}
