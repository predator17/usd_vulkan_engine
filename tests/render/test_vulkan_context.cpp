#include <catch2/catch_all.hpp>
#include <render/vulkan_context.hpp>
#include <render/vulkan_swapchain.hpp>
#include "glfw_test_fixture.hpp"

#include <cstring>
#include <vector>

using usd_vk::VulkanContext;
using usd_vk::VulkanQueueFamilyIndices;

TEST_CASE("VulkanContext: Default construction", "[render][vulkan][context]") {
    VulkanContext context;

    REQUIRE_FALSE(context.isInitialized());
    REQUIRE(context.getInstance() == vk::Instance());
    REQUIRE(context.getPhysicalDevice() == vk::PhysicalDevice());
    REQUIRE(context.getDevice() == vk::Device());
    REQUIRE(context.getSurface() == vk::SurfaceKHR());
    REQUIRE(context.getCommandPool() == vk::CommandPool());
    REQUIRE(context.getVmaAllocator() == VK_NULL_HANDLE);
    REQUIRE(context.getGraphicsQueueFamilyIndex() == UINT32_MAX);
    REQUIRE(context.getPresentQueueFamilyIndex() == UINT32_MAX);
}

TEST_CASE("VulkanContext: Process-lifetime GLFW availability", "[render][vulkan][context]") {
    auto& guard = usd_vk::test::GlfwProcessGuard::instance();
    if (!guard.isAvailable()) {
        SKIP("No display/GLFW Vulkan support available");
    }
    REQUIRE(guard.isGlfwInitialized());
    REQUIRE(guard.isAvailable());
}

TEST_CASE("VulkanContext: Initialize with validation and Vulkan 1.3+ features",
          "[render][vulkan][context][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);

    REQUIRE(fx.context.isInitialized());
    REQUIRE(fx.context.getApiVersion() >= VK_API_VERSION_1_3);
    REQUIRE(fx.context.getInstance() != vk::Instance());
    REQUIRE(fx.context.getPhysicalDevice() != vk::PhysicalDevice());
    REQUIRE(fx.context.getDevice() != vk::Device());
    REQUIRE(fx.context.getSurface() != vk::SurfaceKHR());
    REQUIRE(fx.context.getGraphicsQueue() != vk::Queue());
    REQUIRE(fx.context.getPresentQueue() != vk::Queue());
    REQUIRE(fx.context.getCommandPool() != vk::CommandPool());
    REQUIRE(fx.context.getVmaAllocator() != VK_NULL_HANDLE);
    REQUIRE(fx.context.getSwapchain().isInitialized());

    VulkanQueueFamilyIndices indices = fx.context.getQueueFamilyIndices();
    REQUIRE(indices.isComplete());
    REQUIRE(fx.context.getGraphicsQueueFamilyIndex() == indices.graphicsFamily.value());
    REQUIRE(fx.context.getPresentQueueFamilyIndex() == indices.presentFamily.value());

    // Log capability telemetry
    INFO("API Version: " << VK_API_VERSION_MAJOR(fx.context.getApiVersion()) << "."
                         << VK_API_VERSION_MINOR(fx.context.getApiVersion()));
    INFO("Dynamic Rendering: " << fx.context.supportsDynamicRendering());
    INFO("Ray Tracing: " << fx.context.supportsRayTracing());
    INFO("Buffer Device Address: " << fx.context.supportsBufferDeviceAddress());
    INFO("Validation Enabled: " << fx.context.isValidationEnabled());

    REQUIRE(fx.context.supportsDynamicRendering());
    fx.context.waitIdle();
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("VulkanContext: Initialize without validation",
          "[render][vulkan][context][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, false);
    SKIP_IF_NO_DISPLAY(fx);

    REQUIRE(fx.context.isInitialized());
    REQUIRE_FALSE(fx.context.isValidationEnabled());
    REQUIRE(fx.context.getApiVersion() >= VK_API_VERSION_1_3);
    REQUIRE(fx.context.getVmaAllocator() != VK_NULL_HANDLE);
}

TEST_CASE("VulkanContext: Double initialization rejected",
          "[render][vulkan][context][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);

    REQUIRE(fx.context.isInitialized());
    REQUIRE_FALSE(fx.context.initialize(fx.window.get(), true));
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("VulkanContext: Shutdown and reinitialize",
          "[render][vulkan][context][VulkanGPUTests]") {
    usd_vk::test::ScopedGlfwWindow window(800, 600, "ReinitTest");
    if (!window.valid()) {
        SKIP("No display/GLFW window available");
    }

    VulkanContext context;
    REQUIRE(context.initialize(window.get(), true));
    REQUIRE(context.isInitialized());

    context.shutdown();
    REQUIRE_FALSE(context.isInitialized());
    REQUIRE(context.getInstance() == vk::Instance());
    REQUIRE(context.getDevice() == vk::Device());
    REQUIRE(context.getVmaAllocator() == VK_NULL_HANDLE);

    // Double shutdown must be safe
    REQUIRE_NOTHROW(context.shutdown());

    // Re-initialize on the same window
    REQUIRE(context.initialize(window.get(), true));
    REQUIRE(context.isInitialized());
    REQUIRE(context.getValidationErrorCount() == 0);

    context.shutdown();
}

TEST_CASE("VulkanContext: Move semantics", "[render][vulkan][context][VulkanGPUTests]") {
    usd_vk::test::ScopedGlfwWindow window(640, 480, "MoveContextTest");
    if (!window.valid()) {
        SKIP("No display/GLFW window available");
    }

    VulkanContext ctx1;
    REQUIRE(ctx1.initialize(window.get(), true));
    vk::Device originalDevice = ctx1.getDevice();
    VmaAllocator originalVma = ctx1.getVmaAllocator();

    VulkanContext ctx2(std::move(ctx1));
    REQUIRE_FALSE(ctx1.isInitialized());
    REQUIRE(ctx1.getDevice() == vk::Device());
    REQUIRE(ctx1.getVmaAllocator() == VK_NULL_HANDLE);

    REQUIRE(ctx2.isInitialized());
    REQUIRE(ctx2.getDevice() == originalDevice);
    REQUIRE(ctx2.getVmaAllocator() == originalVma);

    VulkanContext ctx3;
    ctx3 = std::move(ctx2);
    REQUIRE_FALSE(ctx2.isInitialized());
    REQUIRE(ctx3.isInitialized());
    REQUIRE(ctx3.getDevice() == originalDevice);
    REQUIRE(ctx3.getValidationErrorCount() == 0);

    ctx3.shutdown();
}

TEST_CASE("VulkanContext: Multiple independent contexts",
          "[render][vulkan][context][VulkanGPUTests]") {
    usd_vk::test::ScopedGlfwWindow window1(640, 480, "MultiCtx1");
    usd_vk::test::ScopedGlfwWindow window2(640, 480, "MultiCtx2");
    if (!window1.valid() || !window2.valid()) {
        SKIP("No display/GLFW window available");
    }

    VulkanContext ctx1;
    VulkanContext ctx2;

    REQUIRE(ctx1.initialize(window1.get(), true));
    REQUIRE(ctx2.initialize(window2.get(), true));
    REQUIRE(ctx1.getDevice() != ctx2.getDevice());
    REQUIRE(ctx1.getValidationErrorCount() == 0);
    REQUIRE(ctx2.getValidationErrorCount() == 0);

    ctx2.shutdown();
    ctx1.shutdown();
}

TEST_CASE("VulkanContext: Instance layers and extensions enumeration",
          "[render][vulkan][context]") {
    std::vector<vk::ExtensionProperties> extensions = vk::enumerateInstanceExtensionProperties();
    REQUIRE_FALSE(extensions.empty());

    bool foundSurface = false;
    for (const auto& ext : extensions) {
        if (std::strcmp(ext.extensionName.data(), VK_KHR_SURFACE_EXTENSION_NAME) == 0) {
            foundSurface = true;
            break;
        }
    }
    REQUIRE(foundSurface);

    std::vector<vk::LayerProperties> layers = vk::enumerateInstanceLayerProperties();
    INFO("Instance layers available: " << layers.size());
}

TEST_CASE("VulkanContext: Device extensions and memory type lookup",
          "[render][vulkan][context][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    std::vector<vk::ExtensionProperties> extensions =
        fx.context.getPhysicalDevice().enumerateDeviceExtensionProperties();
    REQUIRE_FALSE(extensions.empty());

    bool foundSwapchain = false;
    for (const auto& ext : extensions) {
        if (std::strcmp(ext.extensionName.data(), VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0) {
            foundSwapchain = true;
            break;
        }
    }
    REQUIRE(foundSwapchain);

    uint32_t hostMem = fx.context.findMemoryType(
        0xFFFFFFFFu,
        vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent
    );
    REQUIRE(hostMem != UINT32_MAX);
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}
