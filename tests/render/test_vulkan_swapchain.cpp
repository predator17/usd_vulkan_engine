#include <catch2/catch_all.hpp>
#include <render/vulkan_context.hpp>
#include <render/vulkan_swapchain.hpp>
#include "glfw_test_fixture.hpp"

using usd_vk::VulkanContext;
using usd_vk::VulkanSwapchain;

TEST_CASE("VulkanSwapchain: Default construction", "[render][vulkan][swapchain]") {
    VulkanSwapchain swapchain;

    REQUIRE_FALSE(swapchain.isInitialized());
    REQUIRE(swapchain.getSwapchain() == vk::SwapchainKHR());
    REQUIRE(swapchain.getRenderPass() == vk::RenderPass());
    REQUIRE(swapchain.getImageViews().empty());
    REQUIRE(swapchain.getFramebuffers().empty());
    REQUIRE(swapchain.getImageCount() == 0);
    REQUIRE(swapchain.getImageFormat() == vk::Format::eUndefined);
    REQUIRE(swapchain.getDepthFormat() == vk::Format::eUndefined);
}

TEST_CASE("VulkanSwapchain: Context-owned swapchain properties and depth format",
          "[render][vulkan][swapchain][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    const VulkanSwapchain& swapchain = fx.context.getSwapchain();
    REQUIRE(swapchain.isInitialized());
    REQUIRE(swapchain.getSwapchain() != vk::SwapchainKHR());
    REQUIRE(swapchain.getRenderPass() != vk::RenderPass());
    REQUIRE(swapchain.getImageCount() >= 2);
    REQUIRE(swapchain.getImageViews().size() == swapchain.getImageCount());
    REQUIRE(swapchain.getFramebuffers().size() == swapchain.getImageCount());
    REQUIRE(swapchain.getImageFormat() != vk::Format::eUndefined);
    REQUIRE(swapchain.getExtent().width > 0);
    REQUIRE(swapchain.getExtent().height > 0);
    REQUIRE(swapchain.getDepthImage() != vk::Image());
    REQUIRE(swapchain.getDepthImageView() != vk::ImageView());

    vk::Format depthFmt = swapchain.getDepthFormat();
    const bool validDepthFormat =
        (depthFmt == vk::Format::eD32Sfloat) ||
        (depthFmt == vk::Format::eD32SfloatS8Uint) ||
        (depthFmt == vk::Format::eD24UnormS8Uint);
    REQUIRE(validDepthFormat);

    for (const auto& iv : swapchain.getImageViews()) {
        REQUIRE(iv != vk::ImageView());
    }
    for (const auto& fb : swapchain.getFramebuffers()) {
        REQUIRE(fb != vk::Framebuffer());
    }

    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("VulkanSwapchain: Recreate at multiple extents",
          "[render][vulkan][swapchain][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    VulkanSwapchain& swapchain = fx.context.getSwapchain();

    REQUIRE(swapchain.recreate(fx.context, 640, 480));
    REQUIRE(swapchain.isInitialized());
    REQUIRE(swapchain.getSwapchain() != vk::SwapchainKHR());
    REQUIRE(swapchain.getRenderPass() != vk::RenderPass());
    REQUIRE(swapchain.getImageViews().size() == swapchain.getFramebuffers().size());

    REQUIRE(swapchain.recreate(fx.context, 1280, 720));
    REQUIRE(swapchain.isInitialized());
    REQUIRE(swapchain.getImageCount() >= 2);

    // Zero extent must be rejected gracefully (minimized window)
    REQUIRE_FALSE(swapchain.recreate(fx.context, 0, 0));

    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("VulkanSwapchain: Double creation protection and safe double cleanup",
          "[render][vulkan][swapchain][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    // Release context's swapchain before creating a standalone swapchain on the same surface
    // (Vulkan WSI prohibits two active swapchains on one VkSurfaceKHR)
    fx.context.getSwapchain().cleanup(fx.context);
    REQUIRE_FALSE(fx.context.getSwapchain().isInitialized());

    VulkanSwapchain swapchain;

    // Cleanup before create must be a safe no-op
    REQUIRE_NOTHROW(swapchain.cleanup(fx.context));
    REQUIRE_FALSE(swapchain.isInitialized());

    vk::Extent2D extent{800, 600};
    REQUIRE(swapchain.create(fx.context, extent));
    REQUIRE(swapchain.isInitialized());

    // Second create while initialized must fail
    REQUIRE_FALSE(swapchain.create(fx.context, extent));

    // Cleanup nulls all handles and clears vectors
    swapchain.cleanup(fx.context);
    REQUIRE_FALSE(swapchain.isInitialized());
    REQUIRE(swapchain.getSwapchain() == vk::SwapchainKHR());
    REQUIRE(swapchain.getRenderPass() == vk::RenderPass());
    REQUIRE(swapchain.getImageViews().empty());
    REQUIRE(swapchain.getFramebuffers().empty());
    REQUIRE(swapchain.getImageCount() == 0);

    // Double cleanup must be safe (no double-free)
    REQUIRE_NOTHROW(swapchain.cleanup(fx.context));

    // Can recreate cleanly after cleanup
    REQUIRE(swapchain.create(fx.context, extent));
    REQUIRE(swapchain.isInitialized());

    swapchain.cleanup(fx.context);
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}
