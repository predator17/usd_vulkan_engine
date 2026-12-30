#include "glfw_test_fixture.hpp"
#include <catch2/catch_all.hpp>
#include <render/vulkan_context.hpp>
#include <render/vulkan_swapchain.hpp>

#include <array>
#include <utility>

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
    const bool validDepthFormat = (depthFmt == vk::Format::eD32Sfloat) || (depthFmt == vk::Format::eD32SfloatS8Uint) ||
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

TEST_CASE("VulkanSwapchain: 15-cycle resize, 0x0 minimize/restore, render-pass execution, and zero VMA VRAM leak",
          "[render][vulkan][swapchain][vram][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(1280, 720, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    VulkanSwapchain& swapchain = fx.context.getSwapchain();

    auto executeClearPass = [&](const VulkanSwapchain& sc, float r, float g, float b) {
        REQUIRE(sc.isInitialized());
        REQUIRE(sc.getImageCount() >= 2u);
        REQUIRE(sc.getImageViews().size() == sc.getFramebuffers().size());
        const vk::Extent2D ext = sc.getExtent();
        REQUIRE(ext.width > 0u);
        REQUIRE(ext.height > 0u);

        vk::Device dev = fx.context.getDevice();
        vk::SemaphoreCreateInfo semInfo{};
        vk::Semaphore imgAvail, renderDone;
        REQUIRE(dev.createSemaphore(&semInfo, nullptr, &imgAvail) == vk::Result::eSuccess);
        REQUIRE(dev.createSemaphore(&semInfo, nullptr, &renderDone) == vk::Result::eSuccess);
        vk::FenceCreateInfo fenceInfo{};
        vk::Fence inFlight;
        REQUIRE(dev.createFence(&fenceInfo, nullptr, &inFlight) == vk::Result::eSuccess);

        uint32_t imgIdx = 0u;
        const vk::Result acqRes = dev.acquireNextImageKHR(sc.getSwapchain(), UINT64_MAX, imgAvail, nullptr, &imgIdx);
        REQUIRE((acqRes == vk::Result::eSuccess || acqRes == vk::Result::eSuboptimalKHR));
        REQUIRE(imgIdx < sc.getFramebuffers().size());

        vk::CommandBufferAllocateInfo allocInfo{};
        allocInfo.setCommandPool(fx.context.getCommandPool())
            .setLevel(vk::CommandBufferLevel::ePrimary)
            .setCommandBufferCount(1u);
        vk::CommandBuffer cmd;
        REQUIRE(dev.allocateCommandBuffers(&allocInfo, &cmd) == vk::Result::eSuccess);

        vk::CommandBufferBeginInfo beginInfo{vk::CommandBufferUsageFlagBits::eOneTimeSubmit};
        REQUIRE(cmd.begin(&beginInfo) == vk::Result::eSuccess);

        std::array<vk::ClearValue, 2> clears{};
        clears[0].color = vk::ClearColorValue(std::array<float, 4>{r, g, b, 1.0f});
        clears[1].depthStencil = vk::ClearDepthStencilValue{1.0f, 0u};

        vk::RenderPassBeginInfo rpBegin{};
        rpBegin.setRenderPass(sc.getRenderPass())
            .setFramebuffer(sc.getFramebuffers()[imgIdx])
            .setRenderArea(vk::Rect2D{{0, 0}, ext})
            .setClearValueCount(static_cast<uint32_t>(clears.size()))
            .setPClearValues(clears.data());

        cmd.beginRenderPass(&rpBegin, vk::SubpassContents::eInline);
        cmd.endRenderPass();
        cmd.end();

        const vk::PipelineStageFlags waitStage = vk::PipelineStageFlagBits::eColorAttachmentOutput;
        vk::SubmitInfo submit{};
        submit.setWaitSemaphoreCount(1u)
            .setPWaitSemaphores(&imgAvail)
            .setPWaitDstStageMask(&waitStage)
            .setCommandBufferCount(1u)
            .setPCommandBuffers(&cmd)
            .setSignalSemaphoreCount(1u)
            .setPSignalSemaphores(&renderDone);
        REQUIRE(fx.context.getGraphicsQueue().submit(1u, &submit, inFlight) == vk::Result::eSuccess);

        const vk::SwapchainKHR rawSc = sc.getSwapchain();
        vk::PresentInfoKHR present{};
        present.setWaitSemaphoreCount(1u)
            .setPWaitSemaphores(&renderDone)
            .setSwapchainCount(1u)
            .setPSwapchains(&rawSc)
            .setPImageIndices(&imgIdx);
        const vk::Result presRes = fx.context.getPresentQueue().presentKHR(&present);
        REQUIRE((presRes == vk::Result::eSuccess || presRes == vk::Result::eSuboptimalKHR));

        REQUIRE(dev.waitForFences(1u, &inFlight, VK_TRUE, UINT64_MAX) == vk::Result::eSuccess);
        fx.context.waitIdle();

        dev.freeCommandBuffers(fx.context.getCommandPool(), 1u, &cmd);
        dev.destroyFence(inFlight);
        dev.destroySemaphore(renderDone);
        dev.destroySemaphore(imgAvail);
    };

    // Establish steady-state baseline at 1280x720
    REQUIRE(swapchain.recreate(fx.context, 1280, 720));
    executeClearPass(swapchain, 0.1f, 0.2f, 0.3f);
    fx.context.waitIdle();

    VmaTotalStatistics baselineStats{};
    vmaCalculateStatistics(fx.context.getVmaAllocator(), &baselineStats);
    const uint32_t baseAllocCount = baselineStats.total.statistics.allocationCount;
    const VkDeviceSize baseAllocBytes = baselineStats.total.statistics.allocationBytes;
    REQUIRE(baseAllocCount > 0u);
    REQUIRE(baseAllocBytes > 0u);

    // 15 resize cycles across diverse aspect ratios + 0x0 minimize rejection + restore
    const std::array<std::pair<uint32_t, uint32_t>, 15> resizeCycle = {{
        {640u, 480u},
        {1600u, 900u},
        {800u, 800u},
        {1024u, 576u},
        {512u, 768u},
        {1280u, 720u},
        {960u, 540u},
        {1440u, 810u},
        {480u, 360u},
        {1280u, 960u},
        {720u, 480u},
        {1366u, 768u},
        {640u, 640u},
        {1024u, 768u},
        {1280u, 720u},
    }};

    for (size_t i = 0; i < resizeCycle.size(); ++i) {
        const auto [w, h] = resizeCycle[i];
        REQUIRE(swapchain.recreate(fx.context, w, h));
        REQUIRE(swapchain.isInitialized());
        REQUIRE(swapchain.getSwapchain() != vk::SwapchainKHR());
        REQUIRE(swapchain.getRenderPass() != vk::RenderPass());
        REQUIRE(swapchain.getDepthImage() != vk::Image());
        REQUIRE(swapchain.getDepthImageView() != vk::ImageView());
        executeClearPass(swapchain, 0.05f * static_cast<float>(i % 10u), 0.2f, 0.4f);

        // Interleave 0x0 minimized-window rejections mid-cycle and confirm swapchain remains valid
        if (i == 4u || i == 10u) {
            REQUIRE_FALSE(swapchain.recreate(fx.context, 0u, 0u));
            REQUIRE(swapchain.isInitialized());
        }
    }

    // Return to baseline 1280x720, sync GPU, and verify ZERO leaked VMA allocations/bytes!
    REQUIRE(swapchain.recreate(fx.context, 1280, 720));
    executeClearPass(swapchain, 0.1f, 0.2f, 0.3f);
    fx.context.waitIdle();

    VmaTotalStatistics afterStats{};
    vmaCalculateStatistics(fx.context.getVmaAllocator(), &afterStats);
    const uint32_t afterAllocCount = afterStats.total.statistics.allocationCount;
    const VkDeviceSize afterAllocBytes = afterStats.total.statistics.allocationBytes;

    INFO("VMA swapchain baseline: allocs=" << baseAllocCount << ", bytes=" << baseAllocBytes
                                           << " | after 15 resizes: allocs=" << afterAllocCount
                                           << ", bytes=" << afterAllocBytes);
    REQUIRE(afterAllocCount == baseAllocCount);
    REQUIRE(afterAllocBytes <= baseAllocBytes + 1024u * 1024u);
    REQUIRE(afterAllocBytes == baseAllocBytes);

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

TEST_CASE("VulkanSwapchain (Issue #2): PresentModePreference::Fifo forces eFifo across create and recreate",
          "[render][vulkan][swapchain][issue2][VulkanGPUTests]") {
    usd_vk::test::ScopedGlfwWindow window(640, 480, "Issue2PresentModeFifo");
    SKIP_IF_NO_DISPLAY(window);

    VulkanContext context;
    context.setPreferredPresentMode(usd_vk::PresentModePreference::Fifo);
    REQUIRE(context.getPreferredPresentMode() == usd_vk::PresentModePreference::Fifo);
    REQUIRE(context.initialize(window.get(), true));

    VulkanSwapchain& swapchain = context.getSwapchain();
    REQUIRE(swapchain.isInitialized());
    REQUIRE(swapchain.getActivePresentMode() == vk::PresentModeKHR::eFifo);

    REQUIRE(swapchain.recreate(context, 800u, 600u));
    REQUIRE(swapchain.getActivePresentMode() == vk::PresentModeKHR::eFifo);

    REQUIRE(context.getValidationErrorCount() == 0u);
    context.shutdown();
}
