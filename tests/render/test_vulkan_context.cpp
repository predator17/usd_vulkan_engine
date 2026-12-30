#include "glfw_test_fixture.hpp"
#include <catch2/catch_all.hpp>
#include <core/path_utils.hpp>
#include <render/gi/accel_structure.hpp>
#include <render/gi/command_pool_ring.hpp>
#include <render/gi/gi_types.hpp>
#include <render/gi/gpu_culling.hpp>
#include <render/gi/gpu_profiler.hpp>
#include <render/gi/gpu_skinning.hpp>
#include <render/gi/volumetric_pass.hpp>
#include <render/vulkan_buffer.hpp>
#include <render/vulkan_context.hpp>
#include <render/vulkan_swapchain.hpp>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/packing.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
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

TEST_CASE("VulkanContext: Surface extension discovery and physical device capability coherence",
          "[render][vulkan][context][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(640, 480, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    // Verify GLFW exposes required WSI extensions including VK_KHR_surface
    uint32_t extCount = 0;
    const char** exts = glfwGetRequiredInstanceExtensions(&extCount);
    REQUIRE(exts != nullptr);
    REQUIRE(extCount >= 2u);
    bool hasKhrSurface = false;
    for (uint32_t i = 0; i < extCount; ++i) {
        if (std::string(exts[i]) == VK_KHR_SURFACE_EXTENSION_NAME) {
            hasKhrSurface = true;
        }
    }
    REQUIRE(hasKhrSurface);

    // Verify physical device limits & engine feature coherence
    const vk::PhysicalDeviceProperties props = fx.context.getPhysicalDevice().getProperties();
    REQUIRE(props.apiVersion >= VK_API_VERSION_1_3);
    REQUIRE(props.limits.maxImageDimension2D >= 4096u);
    REQUIRE(props.limits.maxComputeWorkGroupInvocations >= 128u);
    REQUIRE(fx.context.getMaxBindlessTextures() >= 256u);
    REQUIRE(fx.context.supportsDynamicRendering());
    REQUIRE(fx.context.getVmaAllocatedBytes() > 0u);

    fx.context.waitIdle();
    REQUIRE(fx.context.getValidationErrorCount() == 0);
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

TEST_CASE("VulkanContext: Initialize without validation", "[render][vulkan][context][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, false);
    SKIP_IF_NO_DISPLAY(fx);

    REQUIRE(fx.context.isInitialized());
    REQUIRE_FALSE(fx.context.isValidationEnabled());
    REQUIRE(fx.context.getApiVersion() >= VK_API_VERSION_1_3);
    REQUIRE(fx.context.getVmaAllocator() != VK_NULL_HANDLE);
}

TEST_CASE("VulkanContext: Double initialization rejected", "[render][vulkan][context][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(800, 600, true);
    SKIP_IF_NO_DISPLAY(fx);

    REQUIRE(fx.context.isInitialized());
    REQUIRE_FALSE(fx.context.initialize(fx.window.get(), true));
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("VulkanContext: Shutdown and reinitialize", "[render][vulkan][context][VulkanGPUTests]") {
    usd_vk::test::ScopedGlfwWindow window(800, 600, "ReinitTest");
    if (!window.valid()) {
        SKIP("No display/GLFW window available");
    }

    VulkanContext context;
    REQUIRE(context.initialize(window.get(), true));
    REQUIRE(context.isInitialized());
    REQUIRE_FALSE(context.getDeviceName().empty());

    context.shutdown();
    REQUIRE_FALSE(context.isInitialized());
    REQUIRE(context.getDeviceName().empty());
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
    const std::string originalName = ctx1.getDeviceName();
    REQUIRE_FALSE(originalName.empty());

    VulkanContext ctx2(std::move(ctx1));
    REQUIRE_FALSE(ctx1.isInitialized());
    REQUIRE(ctx1.getDevice() == vk::Device());
    REQUIRE(ctx2.getDeviceName() == originalName);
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

TEST_CASE("VulkanContext: Multiple independent contexts", "[render][vulkan][context][VulkanGPUTests]") {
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

TEST_CASE("VulkanContext: Instance layers and extensions enumeration", "[render][vulkan][context]") {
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

TEST_CASE("VulkanContext: Device extensions and memory type lookup", "[render][vulkan][context][VulkanGPUTests]") {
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

    uint32_t hostMem = fx.context.findMemoryType(0xFFFFFFFFu, vk::MemoryPropertyFlagBits::eHostVisible |
                                                                  vk::MemoryPropertyFlagBits::eHostCoherent);
    REQUIRE(hostMem != UINT32_MAX);
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

// ============================================================================
// Wave 2C: GPU Scalability & RT Verification Suite (RTX 3080, 0 Validation Errors)
// ============================================================================

TEST_CASE("AsyncComputeSync: Dedicated async compute queue and timeline semaphore sync",
          "[render][vulkan][compute][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(640, 480, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    REQUIRE(fx.context.getComputeQueue() != vk::Queue());
    REQUIRE(fx.context.getComputeQueueFamilyIndex() != UINT32_MAX);
    REQUIRE(fx.context.getTimestampPeriodNs() > 0.0f);
    REQUIRE(fx.context.supportsTimelineSemaphore());

    INFO("Dedicated Compute Queue: " << fx.context.hasDedicatedComputeQueue());
    INFO("Graphics Family: " << fx.context.getGraphicsQueueFamilyIndex());
    INFO("Compute Family: " << fx.context.getComputeQueueFamilyIndex());
    INFO("MultiDrawIndirect: " << fx.context.supportsMultiDrawIndirect());
    INFO("DrawIndirectCount: " << fx.context.supportsDrawIndirectCount());
    INFO("TimestampPeriod (ns): " << fx.context.getTimestampPeriodNs());

    if (fx.context.hasDedicatedComputeQueue()) {
        REQUIRE(fx.context.getComputeQueueFamilyIndex() != fx.context.getGraphicsQueueFamilyIndex());
    }

    usd_vk::AsyncComputeSync asyncSync;
    REQUIRE(asyncSync.initialize(fx.context, 2u));
    REQUIRE(asyncSync.isInitialized());
    REQUIRE(asyncSync.getTimelineSemaphore() != vk::Semaphore());
    REQUIRE(asyncSync.isUsingDedicatedComputeQueue() == fx.context.hasDedicatedComputeQueue());

    // Allocate a device-local buffer filled on the compute queue
    usd_vk::VulkanBuffer dstBuf;
    REQUIRE(dstBuf.createVma(fx.context, 1024u,
                             vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc,
                             VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE));

    uint64_t lastVal = 0ull;
    for (uint32_t frame = 0u; frame < 3u; ++frame) {
        vk::CommandBuffer computeCmd = asyncSync.beginComputeCommands(frame);
        REQUIRE(computeCmd != vk::CommandBuffer());
        computeCmd.fillBuffer(dstBuf.getBuffer(), 0u, 1024u, 0xCAFE0000u + frame);
        const uint64_t signaled = asyncSync.submitCompute(frame, lastVal, vk::PipelineStageFlagBits::eTransfer);
        REQUIRE(signaled > lastVal);
        lastVal = signaled;
    }

    REQUIRE(asyncSync.waitHost(lastVal));
    REQUIRE(asyncSync.getCompletedTimelineValue() >= lastVal);

    // Submit a graphics command buffer waiting on the compute timeline value and signaling a new value
    vk::CommandBufferAllocateInfo gfxAllocInfo{};
    gfxAllocInfo.setCommandPool(fx.context.getCommandPool());
    gfxAllocInfo.setLevel(vk::CommandBufferLevel::ePrimary);
    gfxAllocInfo.setCommandBufferCount(1u);
    vk::CommandBuffer gfxCmd;
    REQUIRE(fx.context.getDevice().allocateCommandBuffers(&gfxAllocInfo, &gfxCmd) == vk::Result::eSuccess);
    vk::CommandBufferBeginInfo gfxBeginInfo{};
    gfxBeginInfo.setFlags(vk::CommandBufferUsageFlagBits::eOneTimeSubmit);
    REQUIRE(gfxCmd.begin(&gfxBeginInfo) == vk::Result::eSuccess);
    gfxCmd.end();

    uint64_t gfxSignaled = 0ull;
    REQUIRE(
        asyncSync.submitGraphicsWaitCompute(gfxCmd, lastVal, vk::PipelineStageFlagBits::eAllCommands, &gfxSignaled));
    REQUIRE(gfxSignaled > lastVal);
    REQUIRE(asyncSync.waitHost(gfxSignaled));
    REQUIRE(asyncSync.getCompletedTimelineValue() >= gfxSignaled);

    fx.context.getDevice().freeCommandBuffers(fx.context.getCommandPool(), 1u, &gfxCmd);

    uint32_t readVal = 0u;
    REQUIRE(dstBuf.readback(fx.context, &readVal, sizeof(uint32_t), 0u));
    REQUIRE(readVal == 0xCAFE0002u);

    dstBuf.cleanup(fx.context);
    asyncSync.cleanup(fx.context);
    fx.context.waitIdle();
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("GpuProfiler: Ring-buffered Vulkan timestamp query capture", "[render][vulkan][profiler][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(640, 480, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    usd_vk::GpuProfiler profiler;
    REQUIRE(profiler.initialize(fx.context, 2u, 64u));
    REQUIRE(profiler.isInitialized());

    if (!profiler.isSupported()) {
        profiler.cleanup(fx.context);
        SKIP("GPU does not report timestampValidBits > 0 on graphics queue");
    }

    constexpr vk::DeviceSize kWorkBytes = 16u * 1024u * 1024u;
    usd_vk::VulkanBuffer bufA;
    usd_vk::VulkanBuffer bufB;
    REQUIRE(bufA.createVma(fx.context, kWorkBytes,
                           vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc,
                           VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE));
    REQUIRE(bufB.createVma(fx.context, kWorkBytes,
                           vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc,
                           VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE));

    for (uint32_t frame = 0u; frame < 2u; ++frame) {
        vk::CommandBuffer cmd = fx.context.beginSingleTimeCommands();
        REQUIRE(cmd != vk::CommandBuffer());

        profiler.beginFrame(cmd, frame);

        profiler.beginScope(cmd, frame, "BufferFill");
        for (uint32_t rep = 0u; rep < 4u; ++rep) {
            cmd.fillBuffer(bufA.getBuffer(), 0u, kWorkBytes, 0x12345678u + frame + rep);
        }
        profiler.endScope(cmd, frame, "BufferFill");

        vk::MemoryBarrier mb{};
        mb.setSrcAccessMask(vk::AccessFlagBits::eTransferWrite);
        mb.setDstAccessMask(vk::AccessFlagBits::eTransferRead);
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer, {}, 1u, &mb, 0u,
                            nullptr, 0u, nullptr);

        {
            usd_vk::ScopedGpuProfile scoped(profiler, cmd, frame, "BufferCopy");
            vk::BufferCopy copy{0u, 0u, kWorkBytes};
            for (uint32_t rep = 0u; rep < 4u; ++rep) {
                cmd.copyBuffer(bufA.getBuffer(), bufB.getBuffer(), 1u, &copy);
            }
        }

        REQUIRE(fx.context.endSingleTimeCommands(cmd));

        double totalGpuMs = -1.0;
        const auto timings = profiler.collectResults(fx.context.getDevice(), frame, &totalGpuMs, true);
        REQUIRE(timings.size() == 2u);
        REQUIRE(timings[0].name == "BufferFill");
        REQUIRE(timings[1].name == "BufferCopy");
        REQUIRE(std::isfinite(timings[0].durationMs));
        REQUIRE(std::isfinite(timings[1].durationMs));
        REQUIRE(timings[0].durationMs > 0.0);
        REQUIRE(timings[1].durationMs > 0.0);
        REQUIRE(std::isfinite(totalGpuMs));
        REQUIRE(totalGpuMs > 0.0);
        REQUIRE(profiler.getTotalGpuMs() == Catch::Approx(totalGpuMs));
    }

    bufB.cleanup(fx.context);
    bufA.cleanup(fx.context);
    profiler.cleanup(fx.context);
    fx.context.waitIdle();
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("GpuFrustumCuller: Compute frustum culling matches analytical frustum",
          "[render][vulkan][culling][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(640, 480, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    usd_vk::GpuFrustumCuller culler;
    REQUIRE(culler.initialize(fx.context, 32u));
    REQUIRE(culler.isInitialized());
    REQUIRE(culler.getIndirectBuffer() != vk::Buffer());
    REQUIRE(culler.getDrawCountBuffer() != vk::Buffer());

    // Standard Vulkan right-handed [0, 1] depth camera with Y flip
    glm::mat4 proj = glm::perspectiveRH_ZO(glm::radians(60.0f), 16.0f / 9.0f, 0.5f, 50.0f);
    proj[1][1] *= -1.0f;
    const glm::mat4 view =
        glm::lookAt(glm::vec3(0.0f, 0.0f, 5.0f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::mat4 viewProj = proj * view;

    auto makeInst = [](glm::vec3 bmin, glm::vec3 bmax, uint32_t idx, uint32_t flags = 0u) {
        usd_vk::GpuCullInstance inst{};
        inst.aabbMin = bmin;
        inst.aabbMax = bmax;
        inst.indexCount = 36u + idx * 3u;
        inst.firstIndex = idx * 12u;
        inst.vertexOffset = static_cast<int32_t>(idx * 4u);
        inst.instanceIndex = idx;
        inst.instanceCount = 1u;
        inst.flags = flags;
        return inst;
    };

    const std::vector<usd_vk::GpuCullInstance> instances = {
        // Visible inside frustum
        makeInst({-1.0f, -1.0f, -1.0f}, {1.0f, 1.0f, 1.0f}, 0u),      // origin
        makeInst({1.0f, 0.5f, -6.0f}, {2.0f, 1.5f, -5.0f}, 1u),       // upper-right mid
        makeInst({-2.0f, -1.5f, -20.0f}, {-1.0f, -0.5f, -18.0f}, 2u), // deeper mid
        makeInst({-0.5f, -0.5f, 4.2f}, {0.5f, 0.5f, 4.8f}, 3u),       // intersecting near plane
        makeInst({-1.0f, -1.0f, -43.0f}, {1.0f, 1.0f, -41.0f}, 4u),   // inside far plane
        // Culled outside frustum
        makeInst({-60.0f, -1.0f, -1.0f}, {-58.0f, 1.0f, 1.0f}, 5u),  // far left
        makeInst({58.0f, -1.0f, -1.0f}, {60.0f, 1.0f, 1.0f}, 6u),    // far right
        makeInst({-1.0f, 50.0f, -1.0f}, {1.0f, 52.0f, 1.0f}, 7u),    // far above
        makeInst({-1.0f, -52.0f, -1.0f}, {1.0f, -50.0f, 1.0f}, 8u),  // far below
        makeInst({-1.0f, -1.0f, 15.0f}, {1.0f, 1.0f, 17.0f}, 9u),    // behind camera
        makeInst({-1.0f, -1.0f, -90.0f}, {1.0f, 1.0f, -80.0f}, 10u), // beyond far plane
        // Off-frustum but marked always-visible
        makeInst({90.0f, 90.0f, 90.0f}, {92.0f, 92.0f, 92.0f}, 11u, usd_vk::kCullFlagAlwaysVisible)};

    const auto planes = usd_vk::GpuFrustumCuller::extractFrustumPlanes(viewProj);
    std::unordered_set<uint32_t> expectedVisible;
    for (const auto& inst : instances) {
        const bool forced = (inst.flags & usd_vk::kCullFlagAlwaysVisible) != 0u;
        if (forced || usd_vk::GpuFrustumCuller::isAabbVisible(planes, inst.aabbMin, inst.aabbMax)) {
            expectedVisible.insert(inst.instanceIndex);
        }
    }
    REQUIRE(expectedVisible.size() == 6u);

    REQUIRE(culler.uploadInstances(fx.context, instances));
    REQUIRE(culler.getMaxDrawCount() == instances.size());

    // 1) Culling enabled
    {
        vk::CommandBuffer cmd = fx.context.beginSingleTimeCommands();
        REQUIRE(cmd != vk::CommandBuffer());
        culler.recordCull(cmd, viewProj, true);
        REQUIRE(fx.context.endSingleTimeCommands(cmd));

        const usd_vk::GpuCullStats stats = culler.readbackStats(fx.context);
        REQUIRE(stats.totalInstances == instances.size());
        REQUIRE(stats.visibleInstances < stats.totalInstances);
        REQUIRE(stats.visibleInstances == expectedVisible.size());
        REQUIRE(stats.culledInstances == stats.totalInstances - stats.visibleInstances);

        const auto indirectCmds = culler.readbackIndirectCommands(fx.context);
        REQUIRE(indirectCmds.size() == expectedVisible.size());

        std::unordered_set<uint32_t> gpuVisible;
        for (const auto& dc : indirectCmds) {
            REQUIRE(expectedVisible.contains(dc.firstInstance));
            gpuVisible.insert(dc.firstInstance);
            const auto& src = instances[dc.firstInstance];
            REQUIRE(dc.indexCount == src.indexCount);
            REQUIRE(dc.firstIndex == src.firstIndex);
            REQUIRE(dc.vertexOffset == src.vertexOffset);
            REQUIRE(dc.instanceCount == src.instanceCount);
        }
        REQUIRE(gpuVisible == expectedVisible);
    }

    // 2) Culling disabled -> all instances survive
    {
        vk::CommandBuffer cmd = fx.context.beginSingleTimeCommands();
        REQUIRE(cmd != vk::CommandBuffer());
        culler.recordCull(cmd, viewProj, false);
        REQUIRE(fx.context.endSingleTimeCommands(cmd));

        const usd_vk::GpuCullStats stats = culler.readbackStats(fx.context);
        REQUIRE(stats.totalInstances == instances.size());
        REQUIRE(stats.visibleInstances == instances.size());
        REQUIRE(stats.culledInstances == 0u);
    }

    // 3) RC-NEW-1 regression: Multi-workgroup (> 64 workgroups = > 4096 instances) deterministic
    //    order-preserving compaction (strictly ascending firstInstance across repeated dispatches
    //    and ring-buffered frameSlots -> eliminates coplanar z-fighting under GpuFrustumCuller!).
    {
        constexpr uint32_t kLargeCount = 4300u; // 68 workgroups -> exercises multi-chunk Pass 1 prefix sum!
        std::vector<usd_vk::GpuCullInstance> largeInstances;
        largeInstances.reserve(kLargeCount);
        std::vector<uint32_t> expectedOrder;
        expectedOrder.reserve(kLargeCount);

        for (uint32_t i = 0u; i < kLargeCount; ++i) {
            const uint32_t mod = i % 7u;
            usd_vk::GpuCullInstance inst{};
            inst.indexCount = (mod == 5u) ? 0u : (36u + (i % 13u) * 3u);
            inst.firstIndex = i * 6u;
            inst.vertexOffset = static_cast<int32_t>(i * 2u);
            inst.instanceIndex = i;
            inst.instanceCount = 1u;
            if (mod == 0u || mod == 2u || mod == 4u) {
                // Inside frustum
                inst.aabbMin = {-0.5f, -0.5f, -5.0f};
                inst.aabbMax = {0.5f, 0.5f, -3.0f};
                inst.flags = 0u;
                expectedOrder.push_back(i);
            } else if (mod == 6u) {
                // Outside frustum but forced always-visible
                inst.aabbMin = {120.0f, 120.0f, 120.0f};
                inst.aabbMax = {122.0f, 122.0f, 122.0f};
                inst.flags = usd_vk::kCullFlagAlwaysVisible;
                expectedOrder.push_back(i);
            } else {
                // Culled outside frustum (or zero indexCount when mod == 5)
                inst.aabbMin = {80.0f, 0.0f, -5.0f};
                inst.aabbMax = {82.0f, 2.0f, -3.0f};
                inst.flags = 0u;
            }
            largeInstances.push_back(inst);
        }

        REQUIRE(expectedOrder.size() > 2000u);
        REQUIRE(culler.uploadInstances(fx.context, largeInstances));

        for (uint32_t iter = 0u; iter < 6u; ++iter) {
            const uint32_t slot = iter & 1u;
            vk::CommandBuffer cmd = fx.context.beginSingleTimeCommands();
            REQUIRE(cmd != vk::CommandBuffer());
            culler.recordCull(cmd, viewProj, true, slot);
            REQUIRE(fx.context.endSingleTimeCommands(cmd));

            const auto cmds = culler.readbackIndirectCommands(fx.context, slot);
            REQUIRE(cmds.size() == expectedOrder.size());
            for (size_t k = 0; k < expectedOrder.size(); ++k) {
                REQUIRE(cmds[k].firstInstance == expectedOrder[k]);
                const auto& src = largeInstances[expectedOrder[k]];
                REQUIRE(cmds[k].indexCount == src.indexCount);
                REQUIRE(cmds[k].firstIndex == src.firstIndex);
                REQUIRE(cmds[k].vertexOffset == src.vertexOffset);
            }
        }
    }

    culler.cleanup(fx.context);
    fx.context.waitIdle();
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("GpuSkinner and AccelStructureManager: Compute skinning accuracy and in-place BLAS refit",
          "[render][vulkan][skinning][rt][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(640, 480, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    // Build a 4-vertex, 2-triangle quad mesh with distinct normals, tangents, handedness, UVs, colors
    std::vector<usd_vk::GpuVertex> restVerts(4);
    restVerts[0] = {
        {0.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f, 0.0f}, {1.0f, 0.0f, 0.0f, 1.0f}, {1.0f, 0.2f, 0.1f, 1.0f}};
    restVerts[1] = {
        {1.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 1.0f, 0.0f}, {1.0f, 0.0f, 0.0f, -1.0f}, {0.2f, 1.0f, 0.3f, 1.0f}};
    restVerts[2] = {
        {1.0f, 1.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 1.0f, 1.0f}, {0.3f, 0.4f, 1.0f, 1.0f}};
    restVerts[3] = {{0.0f, 1.0f, 0.5f, 0.0f},
                    glm::vec4(glm::normalize(glm::vec3(1.0f, 1.0f, 1.0f)), 1.0f),
                    glm::vec4(glm::normalize(glm::vec3(1.0f, -1.0f, 0.0f)), -1.0f),
                    {0.9f, 0.8f, 0.7f, 1.0f}};

    const std::vector<uint32_t> indices = {0u, 1u, 2u, 0u, 2u, 3u};

    const std::vector<glm::uvec4> jointIndices = {
        {0u, 0u, 0u, 0u}, {0u, 1u, 0u, 0u}, {1u, 2u, 0u, 0u}, {0u, 1u, 2u, 3u}};
    const std::vector<glm::vec4> jointWeights = {
        {1.0f, 0.0f, 0.0f, 0.0f}, {0.4f, 0.6f, 0.0f, 0.0f}, {0.25f, 0.75f, 0.0f, 0.0f}, {0.1f, 0.2f, 0.3f, 0.4f}};

    vk::BufferUsageFlags vtxUsage = vk::BufferUsageFlagBits::eVertexBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
                                    vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc;
    vk::BufferUsageFlags idxUsage = vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eTransferDst;
    if (fx.context.supportsBufferDeviceAddress()) {
        vtxUsage |= vk::BufferUsageFlagBits::eShaderDeviceAddress;
        idxUsage |= vk::BufferUsageFlagBits::eShaderDeviceAddress;
    }
    if (fx.context.supportsRayTracing()) {
        vtxUsage |= vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR;
        idxUsage |= vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR;
    }

    usd_vk::VulkanBuffer targetVtxBuf;
    usd_vk::VulkanBuffer idxBuf;
    const vk::DeviceSize vtxBytes = restVerts.size() * sizeof(usd_vk::GpuVertex);
    const vk::DeviceSize idxBytes = indices.size() * sizeof(uint32_t);
    REQUIRE(targetVtxBuf.createVma(fx.context, vtxBytes, vtxUsage, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE));
    REQUIRE(targetVtxBuf.uploadViaStaging(fx.context, restVerts.data(), vtxBytes, 0u));
    REQUIRE(idxBuf.createVma(fx.context, idxBytes, idxUsage, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE));
    REQUIRE(idxBuf.uploadViaStaging(fx.context, indices.data(), idxBytes, 0u));

    usd_vk::AccelStructureManager accel;
    REQUIRE(accel.initialize(fx.context, true));
    if (accel.isRayTracingActive()) {
        usd_vk::BlasSubMeshBuildInput sm{};
        sm.vertexBufferAddress = targetVtxBuf.getDeviceAddress(fx.context);
        sm.indexBufferAddress = idxBuf.getDeviceAddress(fx.context);
        sm.vertexCount = static_cast<uint32_t>(restVerts.size());
        sm.vertexStride = sizeof(usd_vk::GpuVertex);
        sm.indexOffset = 0u;
        sm.indexCount = static_cast<uint32_t>(indices.size());
        sm.opaque = true;
        sm.allowUpdate = true;
        REQUIRE(accel.buildAllBLAS(fx.context, {{sm}}, {true}));
        REQUIRE(accel.hasValidBLAS(0u));
        REQUIRE(accel.isPrototypeDynamic(0u));
    }

    usd_vk::GpuSkinner skinner;
    REQUIRE(skinner.initialize(fx.context, 16u));
    REQUIRE(skinner.registerSkinnedMesh(fx.context, 0u, restVerts, jointIndices, jointWeights, targetVtxBuf.getBuffer(),
                                        16u));
    REQUIRE(skinner.hasSkinnedMesh(0u));
    REQUIRE(skinner.getRegisteredMeshCount() == 1u);

    auto runPoseAndVerify = [&](float angleDeg, float scaleX) {
        const std::vector<glm::mat4> joints = {
            glm::translate(glm::mat4(1.0f), glm::vec3(0.5f, -0.25f, 0.1f)) *
                glm::rotate(glm::mat4(1.0f), glm::radians(angleDeg), glm::vec3(0.0f, 1.0f, 0.0f)),
            glm::translate(glm::mat4(1.0f), glm::vec3(-0.3f, 0.7f, 0.2f)) *
                glm::scale(glm::mat4(1.0f), glm::vec3(scaleX, 1.0f, 0.85f)) *
                glm::rotate(glm::mat4(1.0f), glm::radians(angleDeg * 0.5f), glm::vec3(1.0f, 0.0f, 0.0f)),
            glm::rotate(glm::mat4(1.0f), glm::radians(-angleDeg * 0.75f), glm::vec3(0.0f, 0.0f, 1.0f)),
            glm::translate(glm::mat4(1.0f), glm::vec3(0.1f, 0.2f, -0.4f))};

        REQUIRE(skinner.uploadJointMatrices(fx.context, 0u, joints));

        vk::CommandBuffer cmd = fx.context.beginSingleTimeCommands();
        REQUIRE(cmd != vk::CommandBuffer());
        skinner.recordSkinning(cmd);
        if (accel.isRayTracingActive()) {
            REQUIRE(accel.refitPrototypeBLAS(cmd, 0u));
        }
        REQUIRE(fx.context.endSingleTimeCommands(cmd));

        std::vector<usd_vk::GpuVertex> gpuOut(restVerts.size());
        REQUIRE(targetVtxBuf.readback(fx.context, gpuOut.data(), vtxBytes, 0u));

        for (size_t i = 0; i < restVerts.size(); ++i) {
            const glm::uvec4 ji = jointIndices[i];
            const glm::vec4 jw = jointWeights[i];
            const glm::mat4 skinMat =
                joints[ji.x] * jw.x + joints[ji.y] * jw.y + joints[ji.z] * jw.z + joints[ji.w] * jw.w;

            const glm::vec3 expectedPos = glm::vec3(skinMat * glm::vec4(glm::vec3(restVerts[i].posU), 1.0f));
            const glm::mat3 linearMat(skinMat);
            const glm::mat3 normalMat = glm::inverse(glm::transpose(linearMat));
            const glm::vec3 expectedNrm = glm::normalize(normalMat * glm::vec3(restVerts[i].normalV));
            const glm::vec3 expectedTan = glm::normalize(linearMat * glm::vec3(restVerts[i].tangent));

            REQUIRE(glm::length(glm::vec3(gpuOut[i].posU) - expectedPos) <= 1e-4f);
            REQUIRE(gpuOut[i].posU.w == Catch::Approx(restVerts[i].posU.w).margin(1e-5f));
            REQUIRE(glm::length(glm::vec3(gpuOut[i].normalV) - expectedNrm) <= 1e-4f);
            REQUIRE(gpuOut[i].normalV.w == Catch::Approx(restVerts[i].normalV.w).margin(1e-5f));
            REQUIRE(glm::length(glm::vec3(gpuOut[i].tangent) - expectedTan) <= 1e-4f);
            REQUIRE(gpuOut[i].tangent.w == Catch::Approx(restVerts[i].tangent.w).margin(1e-5f));
            REQUIRE(glm::length(gpuOut[i].colorPad - restVerts[i].colorPad) <= 1e-5f);
        }
    };

    // Pose 1 + Pose 2 verifying repeatable in-place GPU BLAS refit without re-allocation
    REQUIRE(accel.isRayTracingActive() == fx.context.supportsRayTracing());
    runPoseAndVerify(35.0f, 1.35f);
    runPoseAndVerify(-50.0f, 0.8f);

    if (accel.isRayTracingActive()) {
        usd_vk::TlasInstanceInput ti{};
        ti.transform = glm::mat4(1.0f);
        ti.instanceCustomIndex = 0u;
        ti.blasIndex = 0u;
        REQUIRE(accel.buildTLAS(fx.context, {ti}));
        REQUIRE(accel.hasValidTLAS());
    }

    skinner.cleanup(fx.context);
    accel.cleanup(fx.context);
    idxBuf.cleanup(fx.context);
    targetVtxBuf.cleanup(fx.context);
    fx.context.waitIdle();
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("VolumetricPass: 3D R16_SFLOAT upload and depth-aware raymarch scattering",
          "[render][vulkan][volumetric][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(640, 480, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    usd_vk::VolumetricPass volPass;
    REQUIRE(volPass.initialize(fx.context));
    REQUIRE(volPass.isInitialized());

    // Build a 16x16x16 dense + emissive spherical cloud centered inside [-1, 1]^3
    constexpr uint32_t kDim = 16u;
    std::vector<float> density(kDim * kDim * kDim, 0.0f);
    std::vector<float> emission(kDim * kDim * kDim, 0.0f);
    for (uint32_t z = 0; z < kDim; ++z) {
        for (uint32_t y = 0; y < kDim; ++y) {
            for (uint32_t x = 0; x < kDim; ++x) {
                const glm::vec3 uvw = (glm::vec3(x, y, z) + 0.5f) / static_cast<float>(kDim);
                const float r = glm::length(uvw - glm::vec3(0.5f));
                const size_t idx = (static_cast<size_t>(z) * kDim + y) * kDim + x;
                if (r < 0.42f) {
                    density[idx] = (1.0f - r / 0.42f) * 2.5f;
                    emission[idx] = (r < 0.2f) ? (1.0f - r / 0.2f) * 1.5f : 0.0f;
                }
            }
        }
    }

    REQUIRE(volPass.uploadVolumeData(fx.context, kDim, kDim, kDim, density, emission, glm::vec3(-1.0f, -1.0f, -1.0f),
                                     glm::vec3(1.0f, 1.0f, 1.0f)));
    REQUIRE(volPass.hasVolumeData());
    REQUIRE(volPass.getVolumeDimensions() == glm::uvec3(kDim, kDim, kDim));

    // Create offscreen 64x64 rgba16f HDR storage image and 64x64 D32 depth image
    constexpr uint32_t kW = 64u;
    constexpr uint32_t kH = 64u;
    VmaAllocator alloc = fx.context.getVmaAllocator();
    vk::Device dev = fx.context.getDevice();

    auto createImage2D = [&](vk::Format fmt, vk::ImageUsageFlags usage, vk::ImageAspectFlags aspect, vk::Image& outImg,
                             VmaAllocation& outAlloc, vk::ImageView& outView) {
        VkImageCreateInfo ii{};
        ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = static_cast<VkFormat>(fmt);
        ii.extent = {kW, kH, 1u};
        ii.mipLevels = 1u;
        ii.arrayLayers = 1u;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = static_cast<VkImageUsageFlags>(usage);
        ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VmaAllocationCreateInfo ai{};
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        VkImage raw = VK_NULL_HANDLE;
        REQUIRE(vmaCreateImage(alloc, &ii, &ai, &raw, &outAlloc, nullptr) == VK_SUCCESS);
        outImg = vk::Image(raw);

        vk::ImageViewCreateInfo vi{};
        vi.setImage(outImg);
        vi.setViewType(vk::ImageViewType::e2D);
        vi.setFormat(fmt);
        vi.setSubresourceRange(vk::ImageSubresourceRange{aspect, 0u, 1u, 0u, 1u});
        REQUIRE(dev.createImageView(&vi, nullptr, &outView) == vk::Result::eSuccess);
    };

    vk::Image hdrImg, depthImg;
    VmaAllocation hdrAlloc = VK_NULL_HANDLE, depthAlloc = VK_NULL_HANDLE;
    vk::ImageView hdrView, depthView;

    createImage2D(vk::Format::eR16G16B16A16Sfloat,
                  vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc |
                      vk::ImageUsageFlagBits::eTransferDst,
                  vk::ImageAspectFlagBits::eColor, hdrImg, hdrAlloc, hdrView);
    createImage2D(vk::Format::eD32Sfloat, vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
                  vk::ImageAspectFlagBits::eDepth, depthImg, depthAlloc, depthView);

    glm::mat4 proj = glm::perspectiveRH_ZO(glm::radians(55.0f), 1.0f, 0.1f, 50.0f);
    proj[1][1] *= -1.0f;
    const glm::vec3 camPos(0.0f, 0.0f, 4.0f);
    const glm::mat4 view = glm::lookAt(camPos, glm::vec3(0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::mat4 invViewProj = glm::inverse(proj * view);

    auto runRaymarchAndReadback = [&](float clearDepthVal) -> std::vector<glm::vec4> {
        usd_vk::VulkanBuffer readbackBuf;
        const vk::DeviceSize byteSize = static_cast<vk::DeviceSize>(kW) * kH * 4u * sizeof(uint16_t);
        REQUIRE(readbackBuf.createVma(fx.context, byteSize, vk::BufferUsageFlagBits::eTransferDst,
                                      VMA_MEMORY_USAGE_AUTO,
                                      VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                      vk::MemoryPropertyFlagBits::eHostVisible));

        vk::CommandBuffer cmd = fx.context.beginSingleTimeCommands();
        REQUIRE(cmd != vk::CommandBuffer());

        auto barrierImg = [&](vk::Image img, vk::ImageAspectFlags aspect, vk::ImageLayout oldL, vk::ImageLayout newL,
                              vk::PipelineStageFlags srcS, vk::PipelineStageFlags dstS, vk::AccessFlags srcA,
                              vk::AccessFlags dstA) {
            vk::ImageMemoryBarrier b{};
            b.setOldLayout(oldL);
            b.setNewLayout(newL);
            b.setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
            b.setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
            b.setImage(img);
            b.setSubresourceRange(vk::ImageSubresourceRange{aspect, 0u, 1u, 0u, 1u});
            b.setSrcAccessMask(srcA);
            b.setDstAccessMask(dstA);
            cmd.pipelineBarrier(srcS, dstS, {}, 0u, nullptr, 0u, nullptr, 1u, &b);
        };

        barrierImg(hdrImg, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eUndefined,
                   vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits::eTopOfPipe,
                   vk::PipelineStageFlagBits::eTransfer, {}, vk::AccessFlagBits::eTransferWrite);
        barrierImg(depthImg, vk::ImageAspectFlagBits::eDepth, vk::ImageLayout::eUndefined,
                   vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits::eTopOfPipe,
                   vk::PipelineStageFlagBits::eTransfer, {}, vk::AccessFlagBits::eTransferWrite);

        const vk::ClearColorValue blackClear(std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f});
        const vk::ImageSubresourceRange colorRange{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        cmd.clearColorImage(hdrImg, vk::ImageLayout::eTransferDstOptimal, &blackClear, 1u, &colorRange);

        const vk::ClearDepthStencilValue depthClear{clearDepthVal, 0u};
        const vk::ImageSubresourceRange depthRange{vk::ImageAspectFlagBits::eDepth, 0u, 1u, 0u, 1u};
        cmd.clearDepthStencilImage(depthImg, vk::ImageLayout::eTransferDstOptimal, &depthClear, 1u, &depthRange);

        barrierImg(hdrImg, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eTransferDstOptimal,
                   vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits::eTransfer,
                   vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eTransferWrite,
                   vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);
        barrierImg(depthImg, vk::ImageAspectFlagBits::eDepth, vk::ImageLayout::eTransferDstOptimal,
                   vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits::eTransfer,
                   vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eTransferWrite,
                   vk::AccessFlagBits::eShaderRead);

        volPass.recordRaymarch(cmd, hdrView, depthView, invViewProj, camPos,
                               glm::normalize(glm::vec3(0.6f, 0.8f, 0.5f)), glm::vec3(4.0f, 3.6f, 3.2f), kW, kH, 0u);

        barrierImg(hdrImg, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral,
                   vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits::eComputeShader,
                   vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eShaderWrite,
                   vk::AccessFlagBits::eTransferRead);

        vk::BufferImageCopy region{};
        region.setImageSubresource(vk::ImageSubresourceLayers{vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u});
        region.setImageExtent(vk::Extent3D{kW, kH, 1u});
        cmd.copyImageToBuffer(hdrImg, vk::ImageLayout::eTransferSrcOptimal, readbackBuf.getBuffer(), 1u, &region);

        REQUIRE(fx.context.endSingleTimeCommands(cmd));

        VmaAllocationInfo rbi{};
        vmaGetAllocationInfo(alloc, readbackBuf.getAllocation(), &rbi);
        (void)vmaInvalidateAllocation(alloc, readbackBuf.getAllocation(), 0, byteSize);

        const auto* rawHalf = static_cast<const uint16_t*>(rbi.pMappedData);
        std::vector<glm::vec4> pixels(kW * kH);
        for (size_t i = 0; i < pixels.size(); ++i) {
            pixels[i] = glm::vec4(glm::unpackHalf1x16(rawHalf[i * 4u + 0u]), glm::unpackHalf1x16(rawHalf[i * 4u + 1u]),
                                  glm::unpackHalf1x16(rawHalf[i * 4u + 2u]), glm::unpackHalf1x16(rawHalf[i * 4u + 3u]));
        }
        readbackBuf.cleanup(fx.context);
        return pixels;
    };

    // Unoccluded sky depth = 1.0 -> center hits volume and produces finite non-zero scattered radiance
    const auto openPixels = runRaymarchAndReadback(1.0f);
    for (const auto& p : openPixels) {
        REQUIRE(std::isfinite(p.r));
        REQUIRE(std::isfinite(p.g));
        REQUIRE(std::isfinite(p.b));
        REQUIRE(p.r >= 0.0f);
        REQUIRE(p.g >= 0.0f);
        REQUIRE(p.b >= 0.0f);
    }

    const glm::vec4 centerOpen = openPixels[(kH / 2u) * kW + (kW / 2u)];
    const glm::vec4 cornerOpen = openPixels[0u];
    REQUIRE((centerOpen.r + centerOpen.g + centerOpen.b) > 0.05f);
    REQUIRE((cornerOpen.r + cornerOpen.g + cornerOpen.b) < 1e-4f);

    // Near occluder depth = 0.01 (in front of volume AABB) -> center should be occluded
    const auto occludedPixels = runRaymarchAndReadback(0.01f);
    const glm::vec4 centerOccluded = occludedPixels[(kH / 2u) * kW + (kW / 2u)];
    REQUIRE((centerOccluded.r + centerOccluded.g + centerOccluded.b) < 1e-4f);

    dev.destroyImageView(depthView);
    dev.destroyImageView(hdrView);
    vmaDestroyImage(alloc, static_cast<VkImage>(depthImg), depthAlloc);
    vmaDestroyImage(alloc, static_cast<VkImage>(hdrImg), hdrAlloc);
    volPass.cleanup(fx.context);
    fx.context.waitIdle();
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("ThreadedCommandRecorder: Multi-threaded secondary command buffer recording and execution",
          "[render][vulkan][threading][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(640, 480, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    constexpr uint32_t kWorkerCount = 4u;
    constexpr uint32_t kBatchCount = 8u;
    constexpr uint32_t kImgSize = 64u;

    usd_vk::ThreadedCommandRecorder recorder;
    REQUIRE(recorder.initialize(fx.context, 2u, kWorkerCount));
    REQUIRE(recorder.isInitialized());
    REQUIRE(recorder.getWorkerCount() == kWorkerCount);
    REQUIRE(recorder.getFramesInFlight() == 2u);

    VmaAllocator alloc = fx.context.getVmaAllocator();
    vk::Device dev = fx.context.getDevice();

    VkImageCreateInfo ii{};
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {kImgSize, kImgSize, 1u};
    ii.mipLevels = 1u;
    ii.arrayLayers = 1u;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VkImage rawColor = VK_NULL_HANDLE;
    VmaAllocation colorAlloc = VK_NULL_HANDLE;
    REQUIRE(vmaCreateImage(alloc, &ii, &ai, &rawColor, &colorAlloc, nullptr) == VK_SUCCESS);
    vk::Image colorImg(rawColor);

    vk::ImageViewCreateInfo vi{};
    vi.setImage(colorImg);
    vi.setViewType(vk::ImageViewType::e2D);
    vi.setFormat(vk::Format::eR8G8B8A8Unorm);
    vi.setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u});
    vk::ImageView colorView;
    REQUIRE(dev.createImageView(&vi, nullptr, &colorView) == vk::Result::eSuccess);

    vk::AttachmentDescription att{};
    att.setFormat(vk::Format::eR8G8B8A8Unorm);
    att.setSamples(vk::SampleCountFlagBits::e1);
    att.setLoadOp(vk::AttachmentLoadOp::eClear);
    att.setStoreOp(vk::AttachmentStoreOp::eStore);
    att.setStencilLoadOp(vk::AttachmentLoadOp::eDontCare);
    att.setStencilStoreOp(vk::AttachmentStoreOp::eDontCare);
    att.setInitialLayout(vk::ImageLayout::eUndefined);
    att.setFinalLayout(vk::ImageLayout::eColorAttachmentOptimal);

    vk::AttachmentReference colorRef{0u, vk::ImageLayout::eColorAttachmentOptimal};
    vk::SubpassDescription subpass{};
    subpass.setPipelineBindPoint(vk::PipelineBindPoint::eGraphics);
    subpass.setColorAttachmentCount(1u);
    subpass.setPColorAttachments(&colorRef);

    vk::RenderPassCreateInfo rpInfo{};
    rpInfo.setAttachmentCount(1u);
    rpInfo.setPAttachments(&att);
    rpInfo.setSubpassCount(1u);
    rpInfo.setPSubpasses(&subpass);
    vk::RenderPass renderPass;
    REQUIRE(dev.createRenderPass(&rpInfo, nullptr, &renderPass) == vk::Result::eSuccess);

    vk::FramebufferCreateInfo fbInfo{};
    fbInfo.setRenderPass(renderPass);
    fbInfo.setAttachmentCount(1u);
    fbInfo.setPAttachments(&colorView);
    fbInfo.setWidth(kImgSize);
    fbInfo.setHeight(kImgSize);
    fbInfo.setLayers(1u);
    vk::Framebuffer framebuffer;
    REQUIRE(dev.createFramebuffer(&fbInfo, nullptr, &framebuffer) == vk::Result::eSuccess);

    for (uint32_t frame = 0u; frame < 2u; ++frame) {
        vk::CommandBufferInheritanceInfo inherit{};
        inherit.setRenderPass(renderPass);
        inherit.setSubpass(0u);
        inherit.setFramebuffer(framebuffer);

        std::mutex threadSetMutex;
        std::set<std::thread::id> workerThreadIds;
        std::atomic<uint32_t> executedBatches{0u};
        std::array<uint32_t, kBatchCount> batchWorkerIdx{};

        const auto secondaries = recorder.recordParallel(
            frame, inherit, kBatchCount, [&](vk::CommandBuffer secCmd, uint32_t batchIdx, uint32_t workerIdx) {
                {
                    std::lock_guard<std::mutex> lk(threadSetMutex);
                    workerThreadIds.insert(std::this_thread::get_id());
                    batchWorkerIdx[batchIdx] = workerIdx;
                }
                executedBatches.fetch_add(1u, std::memory_order_relaxed);

                vk::ClearAttachment clearAtt{};
                clearAtt.setAspectMask(vk::ImageAspectFlagBits::eColor);
                clearAtt.setColorAttachment(0u);
                clearAtt.setClearValue(vk::ClearColorValue(std::array<float, 4>{
                    0.1f * static_cast<float>(batchIdx + 1u), 0.2f * static_cast<float>(workerIdx + 1u), 0.5f, 1.0f}));

                const uint32_t tileH = kImgSize / kBatchCount;
                vk::ClearRect clearRect{};
                clearRect.setRect(vk::Rect2D{{0, static_cast<int32_t>(batchIdx * tileH)}, {kImgSize, tileH}});
                clearRect.setBaseArrayLayer(0u);
                clearRect.setLayerCount(1u);
                secCmd.clearAttachments(1u, &clearAtt, 1u, &clearRect);
            });

        REQUIRE(executedBatches.load() == kBatchCount);
        REQUIRE(workerThreadIds.size() >= 2u);
        REQUIRE(secondaries.size() == kWorkerCount);

        const vk::DeviceSize readbackBytes = static_cast<vk::DeviceSize>(kImgSize) * kImgSize * 4u;
        usd_vk::VulkanBuffer staging;
        REQUIRE(staging.createVma(fx.context, readbackBytes,
                                  vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc,
                                  VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT));

        vk::CommandBuffer primary = fx.context.beginSingleTimeCommands();
        REQUIRE(primary != vk::CommandBuffer());

        vk::ClearValue clearVal(vk::ClearColorValue(std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}));
        vk::RenderPassBeginInfo rpBegin{};
        rpBegin.setRenderPass(renderPass);
        rpBegin.setFramebuffer(framebuffer);
        rpBegin.setRenderArea(vk::Rect2D{{0, 0}, {kImgSize, kImgSize}});
        rpBegin.setClearValueCount(1u);
        rpBegin.setPClearValues(&clearVal);

        primary.beginRenderPass(&rpBegin, vk::SubpassContents::eSecondaryCommandBuffers);
        primary.executeCommands(secondaries);
        primary.endRenderPass();

        // Transition rendered image to TransferSrcOptimal and copy to host readback buffer
        vk::ImageMemoryBarrier barrier{};
        barrier.setOldLayout(vk::ImageLayout::eColorAttachmentOptimal)
            .setNewLayout(vk::ImageLayout::eTransferSrcOptimal)
            .setSrcAccessMask(vk::AccessFlagBits::eColorAttachmentWrite)
            .setDstAccessMask(vk::AccessFlagBits::eTransferRead)
            .setImage(colorImg)
            .setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u});
        primary.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::PipelineStageFlagBits::eTransfer,
                                {}, 0u, nullptr, 0u, nullptr, 1u, &barrier);

        vk::BufferImageCopy copyRegion{};
        copyRegion.setImageSubresource(vk::ImageSubresourceLayers{vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u})
            .setImageExtent({kImgSize, kImgSize, 1u});
        primary.copyImageToBuffer(colorImg, vk::ImageLayout::eTransferSrcOptimal, staging.getBuffer(), 1u, &copyRegion);

        REQUIRE(fx.context.endSingleTimeCommands(primary));

        // Verify every tile strip was actually rendered with its exact worker/batch clear color
        std::vector<uint8_t> pixels(static_cast<size_t>(readbackBytes));
        REQUIRE(staging.readback(fx.context, pixels.data(), readbackBytes, 0u));
        const uint32_t tileH = kImgSize / kBatchCount;
        for (uint32_t b = 0u; b < kBatchCount; ++b) {
            const uint32_t yMid = b * tileH + tileH / 2u;
            const uint32_t xMid = kImgSize / 2u;
            const size_t pxIdx = (static_cast<size_t>(yMid) * kImgSize + xMid) * 4u;
            const float expectedR = 0.1f * static_cast<float>(b + 1u);
            const float expectedG = 0.2f * static_cast<float>(batchWorkerIdx[b] + 1u);
            REQUIRE(std::abs(static_cast<float>(pixels[pxIdx + 0u]) / 255.0f - expectedR) <= 0.02f);
            REQUIRE(std::abs(static_cast<float>(pixels[pxIdx + 1u]) / 255.0f - expectedG) <= 0.02f);
            REQUIRE(std::abs(static_cast<float>(pixels[pxIdx + 2u]) / 255.0f - 0.5f) <= 0.02f);
            REQUIRE(pixels[pxIdx + 3u] == 255u);
        }
        staging.cleanup(fx.context);
    }

    dev.destroyFramebuffer(framebuffer);
    dev.destroyRenderPass(renderPass);
    dev.destroyImageView(colorView);
    vmaDestroyImage(alloc, static_cast<VkImage>(colorImg), colorAlloc);
    recorder.cleanup(fx.context);
    fx.context.waitIdle();
    REQUIRE(fx.context.getValidationErrorCount() == 0);
}

TEST_CASE("VulkanContext: Concurrent SingleTimeCommandScope external sync", "[render][vulkan][sync][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(320, 240, /*enableValidation=*/true, "SyncTest");
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.ready());

    // P0-1: 4 concurrent worker threads simultaneously recording & submitting single-time commands
    // must serialize cleanly with 0 Vulkan external sync validation errors.
    constexpr size_t kWorkers = 4u;
    constexpr size_t kItersPerWorker = 6u;
    std::vector<usd_vk::VulkanBuffer> buffers(kWorkers);
    for (size_t w = 0; w < kWorkers; ++w) {
        REQUIRE(buffers[w].createVma(fx.context, 256u,
                                     vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc,
                                     VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE));
    }

    std::atomic<uint32_t> failures{0u};
    {
        std::vector<std::jthread> threads;
        threads.reserve(kWorkers);
        for (size_t w = 0; w < kWorkers; ++w) {
            threads.emplace_back([&, w]() {
                for (size_t it = 0; it < kItersPerWorker; ++it) {
                    const uint32_t pattern = static_cast<uint32_t>(0xA5000000u | (w << 8u) | it);
                    auto scope = fx.context.acquireSingleTimeCommands();
                    if (!scope) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                        continue;
                    }
                    scope.get().fillBuffer(buffers[w].getBuffer(), 0u, 256u, pattern);
                    if (!scope.submitAndWait()) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
            });
        }
    }
    REQUIRE(failures.load() == 0u);

    for (size_t w = 0; w < kWorkers; ++w) {
        uint32_t readVal = 0u;
        REQUIRE(buffers[w].readback(fx.context, &readVal, sizeof(uint32_t), 0u));
        const uint32_t expected = static_cast<uint32_t>(0xA5000000u | (w << 8u) | (kItersPerWorker - 1u));
        REQUIRE(readVal == expected);
        buffers[w].cleanup(fx.context);
    }
    REQUIRE(fx.context.getValidationErrorCount() == 0u);
}

TEST_CASE("VulkanContext (Issue #2): Move-safe telemetry & markDeviceLost() short-circuiting",
          "[render][vulkan][context][issue2][VulkanGPUTests]") {
    usd_vk::test::ScopedGlfwWindow window(320, 240, "Issue2DeviceLostTest");
    SKIP_IF_NO_DISPLAY(window);

    VulkanContext ctx1;
    REQUIRE(ctx1.initialize(window.get(), true));
    REQUIRE_FALSE(ctx1.isDeviceLost());
    REQUIRE(ctx1.getVmaAllocationCount() > 0u);

    const uint64_t waitIdleBefore = ctx1.getWaitIdleCount();
    ctx1.waitIdle();
    REQUIRE(ctx1.getWaitIdleCount() == waitIdleBefore + 1u);

    // Move-construct & move-assign preserve RuntimeState cleanly
    VulkanContext ctx2(std::move(ctx1));
    REQUIRE_FALSE(ctx1.isInitialized());
    REQUIRE_FALSE(ctx1.isDeviceLost());
    REQUIRE(ctx1.getWaitIdleCount() == 0u);
    REQUIRE(ctx2.isInitialized());
    REQUIRE(ctx2.getWaitIdleCount() == waitIdleBefore + 1u);

    VulkanContext ctx3;
    ctx3 = std::move(ctx2);
    REQUIRE_FALSE(ctx2.isInitialized());
    REQUIRE(ctx3.isInitialized());
    REQUIRE_FALSE(ctx3.isDeviceLost());
    REQUIRE(ctx3.getWaitIdleCount() == waitIdleBefore + 1u);

    // Latch synthetic VK_ERROR_DEVICE_LOST and verify all GPU submission/sync helpers short-circuit cleanly
    const uint64_t waitIdleBeforeLost = ctx3.getWaitIdleCount();
    const uint64_t singleTimeBeforeLost = ctx3.getSingleTimeSubmitCount();
    const uint64_t gfxSubmitsBeforeLost = ctx3.getGraphicsSubmitCount();

    ctx3.markDeviceLost("Issue #2 unit test synthetic device lost");
    REQUIRE(ctx3.isDeviceLost());

    ctx3.waitIdle();
    REQUIRE(ctx3.getWaitIdleCount() == waitIdleBeforeLost); // Short-circuited!

    auto emptyScope = ctx3.acquireSingleTimeCommands();
    REQUIRE_FALSE(static_cast<bool>(emptyScope));
    REQUIRE(ctx3.getSingleTimeSubmitCount() == singleTimeBeforeLost);

    vk::SubmitInfo dummySubmit{};
    REQUIRE(ctx3.submitGraphicsQueue(0u, &dummySubmit, vk::Fence()) == vk::Result::eErrorDeviceLost);
    REQUIRE(ctx3.getGraphicsSubmitCount() == gfxSubmitsBeforeLost);

    REQUIRE(ctx3.getValidationErrorCount() == 0u);
    ctx3.shutdown();
    REQUIRE_FALSE(ctx3.isInitialized());
    REQUIRE_FALSE(ctx3.isDeviceLost());
}

TEST_CASE("GpuFrustumCuller (Issue #2): Alternating-slot lazy staging with zero waitIdle & zero VMA churn",
          "[render][vulkan][culling][issue2][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(640, 480, /*enableValidation=*/true, "Issue2CullSlots");
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.ready());

    usd_vk::GpuFrustumCuller culler;
    REQUIRE(culler.initialize(fx.context, 64u, /*framesInFlight=*/2u));

    const glm::mat4 view = glm::lookAt(glm::vec3(0.0f, 0.0f, 5.0f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    glm::mat4 proj = glm::perspectiveRH_ZO(glm::radians(60.0f), 640.0f / 480.0f, 0.1f, 50.0f);
    proj[1][1] *= -1.0f;
    const glm::mat4 viewProj = proj * view;

    auto makeInstances = [](uint32_t visibleCount, uint32_t totalCount) {
        std::vector<usd_vk::GpuCullInstance> out;
        out.reserve(totalCount);
        for (uint32_t i = 0u; i < totalCount; ++i) {
            usd_vk::GpuCullInstance ci{};
            const bool inside = (i < visibleCount);
            ci.aabbMin = inside ? glm::vec3(-0.3f, -0.3f, -1.0f) : glm::vec3(100.0f, 100.0f, 100.0f);
            ci.aabbMax = inside ? glm::vec3(0.3f, 0.3f, 0.0f) : glm::vec3(101.0f, 101.0f, 101.0f);
            ci.indexCount = 36u;
            ci.firstIndex = i * 36u;
            ci.vertexOffset = 0;
            ci.instanceIndex = i;
            ci.instanceCount = 1u;
            ci.flags = 0u;
            out.push_back(ci);
        }
        return out;
    };

    const uint64_t waitIdle0 = fx.context.getWaitIdleCount();
    const uint64_t singleTime0 = fx.context.getSingleTimeSubmitCount();
    const uint32_t vmaAllocs0 = fx.context.getVmaAllocationCount();

    // Generation 1: 5 visible out of 12 (0 waitIdle, 0 single-time submits, 0 VMA allocs!)
    const auto gen1Insts = makeInstances(5u, 12u);
    REQUIRE(culler.stageInstances(fx.context, gen1Insts));
    REQUIRE(fx.context.getWaitIdleCount() == waitIdle0);
    REQUIRE(fx.context.getSingleTimeSubmitCount() == singleTime0);
    REQUIRE(fx.context.getVmaAllocationCount() == vmaAllocs0);
    const uint64_t gen1 = culler.getStagedGeneration();
    REQUIRE(gen1 > 0u);
    REQUIRE(culler.getSlotUploadedGeneration(0u) != gen1);
    REQUIRE(culler.getSlotUploadedGeneration(1u) != gen1);

    // Record slot 0 only -> slot 0 syncs to gen1, slot 1 stays behind until slot 1 records
    {
        auto scope = fx.context.acquireSingleTimeCommands();
        REQUIRE(static_cast<bool>(scope));
        culler.recordCull(scope.get(), viewProj, true, /*frameSlot=*/0u);
        REQUIRE(scope.submitAndWait());
    }
    REQUIRE(culler.getSlotUploadedGeneration(0u) == gen1);
    REQUIRE(culler.getSlotUploadedGeneration(1u) != gen1);
    const auto statsSlot0Gen1 = culler.readbackStats(fx.context, 0u);
    REQUIRE(statsSlot0Gen1.totalInstances == 12u);
    REQUIRE(statsSlot0Gen1.visibleInstances == 5u);

    // Record slot 1 -> slot 1 lazily copies gen1 and produces identical visible count
    {
        auto scope = fx.context.acquireSingleTimeCommands();
        REQUIRE(static_cast<bool>(scope));
        culler.recordCull(scope.get(), viewProj, true, /*frameSlot=*/1u);
        REQUIRE(scope.submitAndWait());
    }
    REQUIRE(culler.getSlotUploadedGeneration(1u) == gen1);
    const auto statsSlot1Gen1 = culler.readbackStats(fx.context, 1u);
    REQUIRE(statsSlot1Gen1.visibleInstances == 5u);

    // Generation 2: shift visibility to 9 out of 12 with ZERO waitIdle / ZERO single-time submits / ZERO VMA allocs
    const uint64_t waitIdle1 = fx.context.getWaitIdleCount();
    const uint64_t singleTime1 = fx.context.getSingleTimeSubmitCount();
    const uint32_t vmaAllocs1 = fx.context.getVmaAllocationCount();
    const auto gen2Insts = makeInstances(9u, 12u);
    REQUIRE(culler.stageInstances(fx.context, gen2Insts));
    REQUIRE(fx.context.getWaitIdleCount() == waitIdle1);
    REQUIRE(fx.context.getSingleTimeSubmitCount() == singleTime1);
    REQUIRE(fx.context.getVmaAllocationCount() == vmaAllocs1);
    const uint64_t gen2 = culler.getStagedGeneration();
    REQUIRE(gen2 > gen1);

    // Execute both alternating slots and confirm both see updated 9 visible draws
    for (uint32_t slot = 0u; slot < 2u; ++slot) {
        auto scope = fx.context.acquireSingleTimeCommands();
        REQUIRE(static_cast<bool>(scope));
        culler.recordCull(scope.get(), viewProj, true, slot);
        REQUIRE(scope.submitAndWait());
        REQUIRE(culler.getSlotUploadedGeneration(slot) == gen2);
        const auto stats = culler.readbackStats(fx.context, slot);
        REQUIRE(stats.totalInstances == 12u);
        REQUIRE(stats.visibleInstances == 9u);
    }

    // Invalidate slot 0 (simulates aborted frame submit after recordCull) -> must re-upload cleanly on next record
    const auto gen3Insts = makeInstances(3u, 12u);
    REQUIRE(culler.stageInstances(fx.context, gen3Insts));
    const uint64_t gen3 = culler.getStagedGeneration();
    REQUIRE(gen3 > gen2);
    {
        auto scope = fx.context.acquireSingleTimeCommands();
        REQUIRE(static_cast<bool>(scope));
        culler.recordCull(scope.get(), viewProj, true, /*frameSlot=*/0u);
        scope.discard(); // Never submitted to GPU!
        culler.invalidateSlotUpload(0u);
    }
    REQUIRE(culler.getSlotUploadedGeneration(0u) != gen3);
    {
        auto scope = fx.context.acquireSingleTimeCommands();
        REQUIRE(static_cast<bool>(scope));
        culler.recordCull(scope.get(), viewProj, true, /*frameSlot=*/0u);
        REQUIRE(scope.submitAndWait());
    }
    REQUIRE(culler.getSlotUploadedGeneration(0u) == gen3);
    REQUIRE(culler.readbackStats(fx.context, 0u).visibleInstances == 3u);

    culler.cleanup(fx.context);
    REQUIRE(fx.context.getValidationErrorCount() == 0u);
}

TEST_CASE("VulkanContext (Issue #2): Zero-BAR1 host staging, bounded VK_TIMEOUT fence & timeline waits",
          "[render][vulkan][context][issue2][VulkanGPUTests]") {
    auto setEnv = [](const char* name, const char* value) {
#ifdef _WIN32
        (void)_putenv_s(name, value ? value : "");
#else
        if (value) {
            (void)setenv(name, value, 1);
        } else {
            (void)unsetenv(name);
        }
#endif
    };
    struct ScopedTimeoutEnv {
        std::string key;
        std::optional<std::string> prev;
        std::function<void(const char*, const char*)> setter;
        ScopedTimeoutEnv(std::string k, const char* v, std::function<void(const char*, const char*)> fn)
            : key(std::move(k)), prev(usd_vk::getEnvVar(key.c_str())), setter(std::move(fn)) {
            setter(key.c_str(), v);
        }
        ~ScopedTimeoutEnv() { setter(key.c_str(), prev ? prev->c_str() : nullptr); }
    };

    // Part A: Zero-BAR1 memory type placement proof for VMA_MEMORY_USAGE_AUTO_PREFER_HOST staging
    {
        usd_vk::test::ScopedVulkanTestContext fx(320, 240, /*enableValidation=*/true, "Issue2ZeroBAR1");
        SKIP_IF_NO_DISPLAY(fx);
        REQUIRE(fx.ready());

        usd_vk::VulkanBuffer hostStaging;
        REQUIRE(hostStaging.createVma(
            fx.context, 256u * 1024u, vk::BufferUsageFlagBits::eTransferSrc, VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
            VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
            vk::MemoryPropertyFlagBits::eHostVisible));
        REQUIRE(hostStaging.getMappedData() != nullptr);

        VkMemoryPropertyFlags memProps = 0u;
        vmaGetAllocationMemoryProperties(fx.context.getVmaAllocator(), hostStaging.getAllocation(), &memProps);
        REQUIRE((memProps & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0u);

        const vk::PhysicalDeviceProperties devProps = fx.context.getPhysicalDevice().getProperties();
        if (devProps.deviceType == vk::PhysicalDeviceType::eDiscreteGpu) {
            // Discrete GPU (e.g. RTX 3080): host staging MUST stay off the 256 MiB DEVICE_LOCAL|HOST_VISIBLE BAR1 heap
            REQUIRE((memProps & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) == 0u);
        } else {
            // Unified-memory iGPU / CPU software rasterizer: HOST_VISIBLE satisfies system RAM placement
            REQUIRE((memProps & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0u);
        }

        // Legacy VulkanBuffer::create() with pure TransferSrc + HostVisible must also avoid BAR1
        usd_vk::VulkanBuffer legacyStaging;
        REQUIRE(legacyStaging.create(fx.context, 64u * 1024u, vk::BufferUsageFlagBits::eTransferSrc,
                                     vk::MemoryPropertyFlagBits::eHostVisible |
                                         vk::MemoryPropertyFlagBits::eHostCoherent));
        VkMemoryPropertyFlags legacyProps = 0u;
        vmaGetAllocationMemoryProperties(fx.context.getVmaAllocator(), legacyStaging.getAllocation(), &legacyProps);
        REQUIRE((legacyProps & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0u);
        if (devProps.deviceType == vk::PhysicalDeviceType::eDiscreteGpu) {
            REQUIRE((legacyProps & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) == 0u);
        } else {
            REQUIRE((legacyProps & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0u);
        }

        legacyStaging.cleanup(fx.context);
        hostStaging.cleanup(fx.context);
        REQUIRE(fx.context.getValidationErrorCount() == 0u);
    }

    // Part B: Real bounded VK_TIMEOUT on an unsubmitted unsignaled fence + invalid env var resilience
    {
        usd_vk::test::ScopedVulkanTestContext fx(320, 240, /*enableValidation=*/true, "Issue2FenceTimeout");
        SKIP_IF_NO_DISPLAY(fx);
        REQUIRE(fx.ready());

        vk::Fence signaledFence;
        vk::FenceCreateInfo signaledInfo(vk::FenceCreateFlagBits::eSignaled);
        REQUIRE(fx.context.getDevice().createFence(&signaledInfo, nullptr, &signaledFence) == vk::Result::eSuccess);

        for (const char* badVal : {"0", "-5", "not_a_number", "10xyz"}) {
            ScopedTimeoutEnv badEnv("USD_VK_FENCE_TIMEOUT_SEC", badVal, setEnv);
            REQUIRE(fx.context.waitForFenceBounded(signaledFence, false, "bad_env_signaled_check") ==
                    vk::Result::eSuccess);
            REQUIRE_FALSE(fx.context.isDeviceLost());
            REQUIRE(fx.context.getFenceTimeoutCount() == 0u);
        }
        fx.context.getDevice().destroyFence(signaledFence);

        // Unsubmitted unsignaled fence (never bound to a queue -> safe to destroy after timeout without VUID-01120)
        vk::Fence unsignaledFence;
        vk::FenceCreateInfo unsignaledInfo{};
        REQUIRE(fx.context.getDevice().createFence(&unsignaledInfo, nullptr, &unsignaledFence) == vk::Result::eSuccess);

        ScopedTimeoutEnv shortTimeout("USD_VK_FENCE_TIMEOUT_SEC", "0.15", setEnv);
        const auto t0 = std::chrono::steady_clock::now();
        const vk::Result waitRes = fx.context.waitForFenceBounded(unsignaledFence, false, "issue2_real_timeout_test");
        const double elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

        REQUIRE(waitRes == vk::Result::eTimeout);
        REQUIRE(elapsedSec >= 0.13);
        REQUIRE(elapsedSec < 1.0);
        REQUIRE(fx.context.isDeviceLost());
        REQUIRE(fx.context.getFenceTimeoutCount() == 1u);

        fx.context.getDevice().destroyFence(unsignaledFence);
        REQUIRE(fx.context.getValidationErrorCount() == 0u);
    }

    // Part C: Bounded AsyncComputeSync::waitHost() timeline semaphore timeout (no UINT64_MAX hang)
    {
        usd_vk::test::ScopedVulkanTestContext fx(320, 240, /*enableValidation=*/true, "Issue2TimelineTimeout");
        SKIP_IF_NO_DISPLAY(fx);
        REQUIRE(fx.ready());

        usd_vk::AsyncComputeSync asyncSync;
        REQUIRE(asyncSync.initialize(fx.context, 2u));

        ScopedTimeoutEnv shortTimeout("USD_VK_FENCE_TIMEOUT_SEC", "0.15", setEnv);
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = asyncSync.waitHost(/*value=*/99999ull); // Default timeoutNs=UINT64_MAX -> bounded!
        const double elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

        REQUIRE_FALSE(ok);
        REQUIRE(elapsedSec >= 0.13);
        REQUIRE(elapsedSec < 1.0);
        REQUIRE(fx.context.isDeviceLost());
        REQUIRE(fx.context.getFenceTimeoutCount() == 1u);

        asyncSync.cleanup(fx.context);
        REQUIRE(fx.context.getValidationErrorCount() == 0u);
    }
}
