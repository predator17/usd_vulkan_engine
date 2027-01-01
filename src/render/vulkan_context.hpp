#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include <vk_mem_alloc.h>
#include <vulkan/vulkan.hpp>

// Forward declaration for GLFWwindow
struct GLFWwindow;
#include "vulkan_swapchain.hpp"

namespace usd_vk {

struct VulkanQueueFamilyIndices {
    std::optional<uint32_t> graphicsFamily;
    std::optional<uint32_t> presentFamily;
    std::optional<uint32_t> computeFamily;
    bool hasDedicatedCompute = false;

    bool isComplete() const { return graphicsFamily.has_value() && presentFamily.has_value(); }
};

class VulkanContext {
public:
    VulkanContext();
    ~VulkanContext();

    // Non-copyable
    VulkanContext(const VulkanContext&) = delete;
    VulkanContext& operator=(const VulkanContext&) = delete;

    // Movable
    VulkanContext(VulkanContext&& other) noexcept;
    VulkanContext& operator=(VulkanContext&& other) noexcept;

    /**
     * @brief RAII scope for one-time primary command buffers allocated from the dedicated
     *        single-time command pool. Holds the pool mutex across allocation, recording,
     *        synchronized graphics-queue submission, fence wait, and deallocation so
     *        concurrent callers never violate Vulkan external synchronization rules.
     */
    class SingleTimeCommandScope {
    public:
        SingleTimeCommandScope() = default;
        ~SingleTimeCommandScope();

        SingleTimeCommandScope(const SingleTimeCommandScope&) = delete;
        SingleTimeCommandScope& operator=(const SingleTimeCommandScope&) = delete;

        SingleTimeCommandScope(SingleTimeCommandScope&& other) noexcept;
        SingleTimeCommandScope& operator=(SingleTimeCommandScope&& other) noexcept;

        [[nodiscard]] vk::CommandBuffer get() const noexcept { return m_cmd; }
        [[nodiscard]] explicit operator bool() const noexcept { return static_cast<bool>(m_cmd); }

        [[nodiscard]] bool submitAndWait();
        void discard() noexcept;

    private:
        friend class VulkanContext;
        SingleTimeCommandScope(const VulkanContext* ctx, std::unique_lock<std::mutex> poolLock,
                               vk::CommandBuffer cmd) noexcept;

        const VulkanContext* m_context = nullptr;
        std::unique_lock<std::mutex> m_poolLock;
        vk::CommandBuffer m_cmd{};
    };

    [[nodiscard]] bool initialize(GLFWwindow* window, bool enableValidationLayers = true);
    void shutdown() noexcept;

    [[nodiscard]] bool isInitialized() const noexcept { return m_initialized; }

    uint32_t getApiVersion() const { return m_apiVersion; }
    [[nodiscard]] const std::string& getDeviceName() const noexcept { return m_deviceName; }
    bool supportsVulkan14() const { return m_supportsVulkan14; }
    bool supportsRayTracing() const { return m_supportsRayTracing; }
    bool supportsRayTracingPipeline() const { return m_supportsRayTracingPipeline; }
    bool supportsRayTracingMaintenance1() const { return m_supportsRayTracingMaintenance1; }
    bool supportsRayTracingPositionFetch() const { return m_supportsRayTracingPositionFetch; }
    bool hasHardwareSER() const { return m_hasHardwareSER; }
    bool supportsHardwareSER() const { return m_hasHardwareSER; }
    bool supportsInvocationReorderExtension() const { return m_supportsInvocationReorderExt; }
    bool supportsShaderFloat16() const { return m_supportsShaderFloat16; }
    bool supportsStorageBuffer16BitAccess() const { return m_supportsStorageBuffer16BitAccess; }
    bool supportsVulkanMemoryModel() const { return m_supportsVulkanMemoryModel; }
    bool supportsOpacityMicromap() const { return m_supportsOpacityMicromapKHR || m_supportsOpacityMicromapEXT; }
    bool supportsOpacityMicromapKHR() const { return m_supportsOpacityMicromapKHR; }
    bool supportsOpacityMicromapEXT() const { return m_supportsOpacityMicromapEXT; }
    bool supportsCooperativeVector() const { return m_supportsCooperativeVectorEXT || m_supportsCooperativeVectorNV; }
    bool supportsCooperativeVectorEXT() const { return m_supportsCooperativeVectorEXT; }
    bool supportsCooperativeVectorNV() const { return m_supportsCooperativeVectorNV; }
    bool supportsCooperativeMatrix() const { return m_supportsCooperativeMatrix; }
    bool supportsDescriptorHeap() const { return m_supportsDescriptorHeap; }
    uint32_t getShaderGroupHandleSize() const { return m_shaderGroupHandleSize; }
    uint32_t getShaderGroupHandleAlignment() const { return m_shaderGroupHandleAlignment; }
    uint32_t getShaderGroupBaseAlignment() const { return m_shaderGroupBaseAlignment; }
    bool supportsDynamicRendering() const { return m_supportsDynamicRendering; }
    bool supportsBufferDeviceAddress() const { return m_supportsBufferDeviceAddress; }
    bool supportsFillModeNonSolid() const { return m_supportsFillModeNonSolid; }
    bool supportsDrawIndirectCount() const { return m_supportsDrawIndirectCount; }
    bool supportsMultiDrawIndirect() const { return m_supportsMultiDrawIndirect; }
    bool supportsDrawIndirectFirstInstance() const { return m_supportsDrawIndirectFirstInstance; }
    bool supportsTimelineSemaphore() const { return m_supportsTimelineSemaphore; }
    bool supportsDescriptorIndexing() const { return m_supportsDescriptorIndexing; }
    bool supportsNonUniformSampledImageIndexing() const { return m_supportsNonUniformSampledImageIndexing; }
    bool supportsDescriptorBindingPartiallyBound() const { return m_supportsDescriptorBindingPartiallyBound; }
    bool supportsDescriptorBindingSampledImageUpdateAfterBind() const {
        return m_supportsDescriptorBindingSampledImageUpdateAfterBind;
    }
    bool supportsRuntimeDescriptorArray() const { return m_supportsRuntimeDescriptorArray; }
    uint32_t getMaxBindlessTextures() const { return m_maxBindlessTextures; }
    uint64_t getDeviceLocalVramBytes() const { return m_deviceLocalVramBytes; }
    uint64_t getVmaAllocatedBytes() const;
    uint64_t getVmaBlockBytes() const;
    uint32_t getVmaAllocationCount() const;
    bool isValidationEnabled() const { return m_validationEnabled; }

    uint32_t getValidationErrorCount() const;
    void resetValidationErrorCount();

    // Runtime GPU stability state, bounded waits, and submission/sync telemetry (move-safe)
    [[nodiscard]] bool isDeviceLost() const noexcept;
    void markDeviceLost(const char* reason) const noexcept;
    bool checkDeviceLost(vk::Result res, const char* site) const noexcept;
    bool checkDeviceLost(VkResult res, const char* site) const noexcept;
    [[nodiscard]] vk::Result waitForFenceBounded(vk::Fence fence, bool isSingleTime, const char* site) const;
    [[nodiscard]] vk::Result waitForTimelineSemaphoreBounded(vk::Semaphore semaphore, uint64_t value,
                                                             const char* site) const;

    [[nodiscard]] uint64_t getWaitIdleCount() const noexcept;
    [[nodiscard]] uint64_t getSingleTimeSubmitCount() const noexcept;
    [[nodiscard]] uint64_t getGraphicsSubmitCount() const noexcept;
    [[nodiscard]] uint64_t getFenceTimeoutCount() const noexcept;

    void setPreferredPresentMode(PresentModePreference pref) { m_swapchain.setPresentModePreference(pref); }
    PresentModePreference getPreferredPresentMode() const { return m_swapchain.getPresentModePreference(); }

    VmaAllocator getVmaAllocator() const { return m_vmaAllocator; }
    void waitIdle() const;
    /**
     * @brief Drain in-flight GPU work before destroying Vulkan resources during shutdown.
     *
     * Unlike `waitIdle()` (which short-circuits once `deviceLost` is latched to avoid
     * spurious runtime stalls), shutdown still invokes `vkDeviceWaitIdle` whenever no
     * bounded fence timeout occurred: per Vulkan §5.2.3 a truly lost device returns
     * `VK_ERROR_DEVICE_LOST` promptly while retiring pending submissions, and a live
     * device (e.g. synthetic device-lost test) finishes in-flight command buffers so
     * resource destruction emits zero VUID errors.
     */
    void waitIdleForShutdown() const noexcept;

    vk::Instance getInstance() const { return m_instance; }
    vk::PhysicalDevice getPhysicalDevice() const { return m_physicalDevice; }
    vk::Device getDevice() const { return m_device; }
    vk::SurfaceKHR getSurface() const { return m_surface; }
    vk::Queue getGraphicsQueue() const { return m_graphicsQueue; }
    vk::Queue getPresentQueue() const { return m_presentQueue; }
    vk::Queue getComputeQueue() const { return m_computeQueue; }
    uint32_t getGraphicsQueueFamilyIndex() const { return m_queueFamilyIndices.graphicsFamily.value_or(UINT32_MAX); }
    uint32_t getPresentQueueFamilyIndex() const { return m_queueFamilyIndices.presentFamily.value_or(UINT32_MAX); }
    uint32_t getComputeQueueFamilyIndex() const { return m_queueFamilyIndices.computeFamily.value_or(UINT32_MAX); }
    bool hasDedicatedComputeQueue() const { return m_hasDedicatedComputeQueue; }
    float getTimestampPeriodNs() const { return m_timestampPeriodNs; }
    uint32_t getGraphicsTimestampValidBits() const { return m_graphicsTimestampValidBits; }
    uint32_t getComputeTimestampValidBits() const { return m_computeTimestampValidBits; }
    VulkanQueueFamilyIndices getQueueFamilyIndices() const { return m_queueFamilyIndices; }

    VulkanSwapchain& getSwapchain() { return m_swapchain; }
    const VulkanSwapchain& getSwapchain() const { return m_swapchain; }

    vk::CommandPool getCommandPool() const { return m_commandPool; }
    GLFWwindow* getWindow() const { return m_window; }

    bool getFramebufferResized() const { return m_framebufferResized; }
    void setFramebufferResized(bool resized) { m_framebufferResized = resized; }

    float getElapsedTime() const { return m_elapsedTime; }
    void setElapsedTime(float time) { m_elapsedTime = time; }

    /**
     * @brief Find memory type with given properties
     * @param typeFilter Bit mask of memory types to consider
     * @param properties Required memory properties
     * @return Memory type index, or UINT32_MAX if not found
     */
    uint32_t findMemoryType(uint32_t typeFilter, vk::MemoryPropertyFlags properties) const;

    /**
     * @brief Thread-safe submission to the graphics queue (externally synchronized).
     */
    [[nodiscard]] vk::Result submitGraphicsQueue(uint32_t submitCount, const vk::SubmitInfo* submits,
                                                 vk::Fence fence) const;

    /**
     * @brief Acquire an RAII-locked single-time command buffer from the dedicated transient pool.
     */
    [[nodiscard]] SingleTimeCommandScope acquireSingleTimeCommands() const;

    /**
     * @brief Allocate and begin a one-time-submit primary command buffer while holding the
     *        single-time pool lock until the matching `endSingleTimeCommands()` call.
     */
    [[nodiscard]] vk::CommandBuffer beginSingleTimeCommands() const;

    /**
     * @brief End, submit (with graphics queue synchronization), wait for completion, free,
     *        and release the single-time pool lock acquired by `beginSingleTimeCommands()`.
     */
    [[nodiscard]] bool endSingleTimeCommands(vk::CommandBuffer commandBuffer) const;

private:
    struct DebugCallbackState {
        std::atomic<uint32_t> errorCount{0};
    };

    struct RuntimeState {
        std::atomic<bool> deviceLost{false};
        std::atomic<uint64_t> waitIdleCount{0};
        std::atomic<uint64_t> singleTimeSubmitCount{0};
        std::atomic<uint64_t> graphicsSubmitCount{0};
        std::atomic<uint64_t> fenceTimeoutCount{0};
    };

    static constexpr std::array<const char*, 1> s_requiredDeviceExtensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};

    bool createInstance(bool enableValidationLayers);
    bool setupDebugMessenger();
    bool createSurface(GLFWwindow* window);
    bool pickPhysicalDevice();
    bool createLogicalDevice();
    bool createCommandPool();
    bool createVmaAllocator();
    VulkanQueueFamilyIndices findQueueFamilies(vk::PhysicalDevice device) const;
    bool checkDeviceExtensionSupport(vk::PhysicalDevice device, std::span<const char* const> requiredExtensions) const;
    bool submitAndFreeSingleTimeCommandLocked(vk::CommandBuffer commandBuffer) const;

    vk::Instance m_instance;
    vk::PhysicalDevice m_physicalDevice;
    vk::Device m_device;
    vk::SurfaceKHR m_surface;
    vk::Queue m_graphicsQueue;
    vk::Queue m_presentQueue;
    vk::Queue m_computeQueue;
    vk::CommandPool m_commandPool;
    vk::CommandPool m_singleTimeCommandPool;
    VmaAllocator m_vmaAllocator = VK_NULL_HANDLE;
    GLFWwindow* m_window = nullptr;

    VulkanSwapchain m_swapchain;

    VulkanQueueFamilyIndices m_queueFamilyIndices;
    uint32_t m_apiVersion = VK_API_VERSION_1_3;
    std::string m_deviceName;
    float m_timestampPeriodNs = 0.0f;
    uint32_t m_graphicsTimestampValidBits = 0u;
    uint32_t m_computeTimestampValidBits = 0u;
    bool m_initialized = false;
    bool m_validationEnabled = false;
    bool m_hasDedicatedComputeQueue = false;
    bool m_supportsVulkan14 = false;
    bool m_supportsRayTracing = false;
    bool m_supportsRayTracingPipeline = false;
    bool m_supportsRayTracingMaintenance1 = false;
    bool m_supportsRayTracingPositionFetch = false;
    bool m_hasHardwareSER = false;
    bool m_supportsInvocationReorderExt = false;
    bool m_supportsShaderFloat16 = false;
    bool m_supportsStorageBuffer16BitAccess = false;
    bool m_supportsVulkanMemoryModel = false;
    bool m_supportsOpacityMicromapKHR = false;
    bool m_supportsOpacityMicromapEXT = false;
    bool m_supportsCooperativeVectorEXT = false;
    bool m_supportsCooperativeVectorNV = false;
    bool m_supportsCooperativeMatrix = false;
    bool m_supportsDescriptorHeap = false;
    uint32_t m_shaderGroupHandleSize = 0u;
    uint32_t m_shaderGroupHandleAlignment = 0u;
    uint32_t m_shaderGroupBaseAlignment = 0u;
    bool m_supportsDynamicRendering = false;
    bool m_supportsBufferDeviceAddress = false;
    bool m_supportsFillModeNonSolid = false;
    bool m_supportsDrawIndirectCount = false;
    bool m_supportsMultiDrawIndirect = false;
    bool m_supportsDrawIndirectFirstInstance = false;
    bool m_supportsTimelineSemaphore = false;
    bool m_supportsDescriptorIndexing = false;
    bool m_supportsNonUniformSampledImageIndexing = false;
    bool m_supportsDescriptorBindingPartiallyBound = false;
    bool m_supportsDescriptorBindingSampledImageUpdateAfterBind = false;
    bool m_supportsRuntimeDescriptorArray = false;
    uint32_t m_maxBindlessTextures = 256u;
    uint64_t m_deviceLocalVramBytes = 0ull;
    bool m_framebufferResized = false;
    float m_elapsedTime = 0.0f;

    VkDebugUtilsMessengerEXT m_debugMessenger = VK_NULL_HANDLE;
    std::unique_ptr<DebugCallbackState> m_debugState;
    std::unique_ptr<RuntimeState> m_runtimeState;
    mutable std::unique_ptr<std::mutex> m_singleTimeCmdMutex;
    mutable std::unique_ptr<std::mutex> m_graphicsQueueMutex;
};

} // namespace usd_vk
