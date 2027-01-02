#include "vulkan_context.hpp"
#include "core/logger.hpp"
#include "core/path_utils.hpp"
#include "gi/gi_types.hpp"
#include "vulkan_swapchain.hpp"

#include <GLFW/glfw3.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace usd_vk {

namespace {

constexpr const char* kValidationLayerName = "VK_LAYER_KHRONOS_validation";

bool isEnvFlagEnabled(const char* name) {
    const auto value = getEnvVar(name);
    return value.has_value() && *value == "1";
}

double resolveFenceTimeoutSeconds(bool validationEnabled) {
    const double defaultSec = validationEnabled ? 120.0 : 90.0;
    const auto envVal = getEnvVar("USD_VK_FENCE_TIMEOUT_SEC");
    if (!envVal.has_value()) {
        return defaultSec;
    }
    char* end = nullptr;
    const double parsed = std::strtod(envVal->c_str(), &end);
    if (end == envVal->c_str() || (end && *end != '\0') || !std::isfinite(parsed) || parsed <= 0.0) {
        return defaultSec;
    }
    return std::clamp(parsed, 0.1, 3600.0);
}

VKAPI_ATTR VkBool32 VKAPI_CALL debugUtilsCallback(VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity,
                                                  VkDebugUtilsMessageTypeFlagsEXT messageType,
                                                  const VkDebugUtilsMessengerCallbackDataEXT* pCallbackData,
                                                  void* pUserData) {
    const char* message =
        (pCallbackData && pCallbackData->pMessage) ? pCallbackData->pMessage : "<empty validation message>";

    if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        // Count genuine Vulkan validation errors (VALIDATION bit) and non-loader errors,
        // while downgrading only ambient host missing third-party layer manifest errors
        // (e.g. stale Windows registry entries like EOSOverlayVkLayer-Win64.json) without
        // masking real Vulkan Loader failures.
        const bool isStaleLoaderManifestError =
            ((messageType & VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT) == 0u) &&
            ((messageType & VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT) != 0u) && pCallbackData != nullptr &&
            pCallbackData->pMessageIdName != nullptr &&
            std::strcmp(pCallbackData->pMessageIdName, "Loader Message") == 0 &&
            std::strstr(message, "loader_get_json: Failed to open JSON file") != nullptr;
        if (pUserData && !isStaleLoaderManifestError) {
            auto* errorCounter = static_cast<std::atomic<uint32_t>*>(pUserData);
            errorCounter->fetch_add(1, std::memory_order_relaxed);
        }
        if (isStaleLoaderManifestError) {
            SPDLOG_WARN("[Vulkan Loader] {}", message);
        } else {
            SPDLOG_ERROR("[Vulkan Validation] {}", message);
        }
    } else if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        SPDLOG_WARN("[Vulkan Validation] {}", message);
    } else if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT) {
        SPDLOG_INFO("[Vulkan Validation] {}", message);
    } else {
        SPDLOG_DEBUG("[Vulkan Validation] {}", message);
    }

    return VK_FALSE;
}

VkDebugUtilsMessengerCreateInfoEXT makeDebugMessengerCreateInfo(void* userData) {
    VkDebugUtilsMessengerCreateInfoEXT info{};
    info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    info.messageSeverity =
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    info.pfnUserCallback = debugUtilsCallback;
    info.pUserData = userData;
    return info;
}

uint32_t stripPatchVersion(uint32_t apiVersion) {
    return VK_MAKE_API_VERSION(0, VK_API_VERSION_MAJOR(apiVersion), VK_API_VERSION_MINOR(apiVersion), 0);
}

bool queryAvailableDeviceExtensions(vk::PhysicalDevice device, std::set<std::string>& outExtensions) {
    outExtensions.clear();
    uint32_t extensionCount = 0;
    vk::Result res = device.enumerateDeviceExtensionProperties(nullptr, &extensionCount, nullptr);
    if (res != vk::Result::eSuccess) {
        return false;
    }

    std::vector<vk::ExtensionProperties> props(extensionCount);
    res = device.enumerateDeviceExtensionProperties(nullptr, &extensionCount, props.data());
    if (res != vk::Result::eSuccess) {
        return false;
    }

    for (const auto& prop : props) {
        outExtensions.emplace(prop.extensionName.data());
    }
    return true;
}

} // namespace

VulkanContext::SingleTimeCommandScope::SingleTimeCommandScope(const VulkanContext* ctx,
                                                              std::unique_lock<std::mutex> poolLock,
                                                              vk::CommandBuffer cmd) noexcept
    : m_context(ctx), m_poolLock(std::move(poolLock)), m_cmd(cmd) {}

VulkanContext::SingleTimeCommandScope::~SingleTimeCommandScope() {
    discard();
}

VulkanContext::SingleTimeCommandScope::SingleTimeCommandScope(SingleTimeCommandScope&& other) noexcept
    : m_context(std::exchange(other.m_context, nullptr)), m_poolLock(std::move(other.m_poolLock)),
      m_cmd(std::exchange(other.m_cmd, vk::CommandBuffer())) {}

VulkanContext::SingleTimeCommandScope&
VulkanContext::SingleTimeCommandScope::operator=(SingleTimeCommandScope&& other) noexcept {
    if (this != &other) {
        discard();
        m_context = std::exchange(other.m_context, nullptr);
        m_poolLock = std::move(other.m_poolLock);
        m_cmd = std::exchange(other.m_cmd, vk::CommandBuffer());
    }
    return *this;
}

bool VulkanContext::SingleTimeCommandScope::submitAndWait() {
    if (!m_context || !m_cmd) {
        return false;
    }
    const VulkanContext* ctx = std::exchange(m_context, nullptr);
    vk::CommandBuffer cmd = std::exchange(m_cmd, vk::CommandBuffer());
    const bool ok = ctx->submitAndFreeSingleTimeCommandLocked(cmd);
    if (m_poolLock.owns_lock()) {
        m_poolLock.unlock();
    }
    return ok;
}

void VulkanContext::SingleTimeCommandScope::discard() noexcept {
    if (m_context && m_cmd && m_context->m_device && m_context->m_singleTimeCommandPool) {
        m_context->m_device.freeCommandBuffers(m_context->m_singleTimeCommandPool, 1u, &m_cmd);
    }
    m_cmd = vk::CommandBuffer();
    m_context = nullptr;
    if (m_poolLock.owns_lock()) {
        m_poolLock.unlock();
    }
}

VulkanContext::VulkanContext()
    : m_debugState(std::make_unique<DebugCallbackState>()), m_runtimeState(std::make_unique<RuntimeState>()),
      m_singleTimeCmdMutex(std::make_unique<std::mutex>()), m_graphicsQueueMutex(std::make_unique<std::mutex>()) {}

VulkanContext::~VulkanContext() {
    shutdown();
}

VulkanContext::VulkanContext(VulkanContext&& other) noexcept
    : m_instance(std::exchange(other.m_instance, vk::Instance())),
      m_physicalDevice(std::exchange(other.m_physicalDevice, vk::PhysicalDevice())),
      m_device(std::exchange(other.m_device, vk::Device())),
      m_surface(std::exchange(other.m_surface, vk::SurfaceKHR())),
      m_graphicsQueue(std::exchange(other.m_graphicsQueue, vk::Queue())),
      m_presentQueue(std::exchange(other.m_presentQueue, vk::Queue())),
      m_computeQueue(std::exchange(other.m_computeQueue, vk::Queue())),
      m_commandPool(std::exchange(other.m_commandPool, vk::CommandPool())),
      m_singleTimeCommandPool(std::exchange(other.m_singleTimeCommandPool, vk::CommandPool())),
      m_vmaAllocator(std::exchange(other.m_vmaAllocator, VK_NULL_HANDLE)),
      m_window(std::exchange(other.m_window, nullptr)), m_swapchain(std::move(other.m_swapchain)),
      m_queueFamilyIndices(std::exchange(other.m_queueFamilyIndices, VulkanQueueFamilyIndices{})),
      m_apiVersion(std::exchange(other.m_apiVersion, VK_API_VERSION_1_3)), m_deviceName(std::move(other.m_deviceName)),
      m_timestampPeriodNs(std::exchange(other.m_timestampPeriodNs, 0.0f)),
      m_graphicsTimestampValidBits(std::exchange(other.m_graphicsTimestampValidBits, 0u)),
      m_computeTimestampValidBits(std::exchange(other.m_computeTimestampValidBits, 0u)),
      m_initialized(std::exchange(other.m_initialized, false)),
      m_validationEnabled(std::exchange(other.m_validationEnabled, false)),
      m_hasDedicatedComputeQueue(std::exchange(other.m_hasDedicatedComputeQueue, false)),
      m_supportsVulkan14(std::exchange(other.m_supportsVulkan14, false)),
      m_supportsRayTracing(std::exchange(other.m_supportsRayTracing, false)),
      m_supportsRayTracingPipeline(std::exchange(other.m_supportsRayTracingPipeline, false)),
      m_supportsRayTracingMaintenance1(std::exchange(other.m_supportsRayTracingMaintenance1, false)),
      m_supportsRayTracingPositionFetch(std::exchange(other.m_supportsRayTracingPositionFetch, false)),
      m_hasHardwareSER(std::exchange(other.m_hasHardwareSER, false)),
      m_supportsInvocationReorderExt(std::exchange(other.m_supportsInvocationReorderExt, false)),
      m_supportsShaderFloat16(std::exchange(other.m_supportsShaderFloat16, false)),
      m_supportsStorageBuffer16BitAccess(std::exchange(other.m_supportsStorageBuffer16BitAccess, false)),
      m_supportsVulkanMemoryModel(std::exchange(other.m_supportsVulkanMemoryModel, false)),
      m_supportsOpacityMicromapKHR(std::exchange(other.m_supportsOpacityMicromapKHR, false)),
      m_supportsOpacityMicromapEXT(std::exchange(other.m_supportsOpacityMicromapEXT, false)),
      m_supportsCooperativeVectorEXT(std::exchange(other.m_supportsCooperativeVectorEXT, false)),
      m_supportsCooperativeVectorNV(std::exchange(other.m_supportsCooperativeVectorNV, false)),
      m_supportsCooperativeMatrix(std::exchange(other.m_supportsCooperativeMatrix, false)),
      m_supportsDescriptorHeap(std::exchange(other.m_supportsDescriptorHeap, false)),
      m_shaderGroupHandleSize(std::exchange(other.m_shaderGroupHandleSize, 0u)),
      m_shaderGroupHandleAlignment(std::exchange(other.m_shaderGroupHandleAlignment, 0u)),
      m_shaderGroupBaseAlignment(std::exchange(other.m_shaderGroupBaseAlignment, 0u)),
      m_supportsDynamicRendering(std::exchange(other.m_supportsDynamicRendering, false)),
      m_supportsBufferDeviceAddress(std::exchange(other.m_supportsBufferDeviceAddress, false)),
      m_supportsFillModeNonSolid(std::exchange(other.m_supportsFillModeNonSolid, false)),
      m_supportsDrawIndirectCount(std::exchange(other.m_supportsDrawIndirectCount, false)),
      m_supportsMultiDrawIndirect(std::exchange(other.m_supportsMultiDrawIndirect, false)),
      m_supportsDrawIndirectFirstInstance(std::exchange(other.m_supportsDrawIndirectFirstInstance, false)),
      m_supportsTimelineSemaphore(std::exchange(other.m_supportsTimelineSemaphore, false)),
      m_supportsDescriptorIndexing(std::exchange(other.m_supportsDescriptorIndexing, false)),
      m_supportsNonUniformSampledImageIndexing(std::exchange(other.m_supportsNonUniformSampledImageIndexing, false)),
      m_supportsDescriptorBindingPartiallyBound(std::exchange(other.m_supportsDescriptorBindingPartiallyBound, false)),
      m_supportsDescriptorBindingSampledImageUpdateAfterBind(
          std::exchange(other.m_supportsDescriptorBindingSampledImageUpdateAfterBind, false)),
      m_supportsRuntimeDescriptorArray(std::exchange(other.m_supportsRuntimeDescriptorArray, false)),
      m_maxBindlessTextures(std::exchange(other.m_maxBindlessTextures, 256u)),
      m_deviceLocalVramBytes(std::exchange(other.m_deviceLocalVramBytes, 0ull)),
      m_framebufferResized(std::exchange(other.m_framebufferResized, false)),
      m_elapsedTime(std::exchange(other.m_elapsedTime, 0.0f)),
      m_debugMessenger(std::exchange(other.m_debugMessenger, VK_NULL_HANDLE)),
      m_debugState(std::move(other.m_debugState)), m_runtimeState(std::move(other.m_runtimeState)),
      m_singleTimeCmdMutex(std::move(other.m_singleTimeCmdMutex)),
      m_graphicsQueueMutex(std::move(other.m_graphicsQueueMutex)) {}

VulkanContext& VulkanContext::operator=(VulkanContext&& other) noexcept {
    if (this != &other) {
        shutdown();

        m_instance = std::exchange(other.m_instance, vk::Instance());
        m_physicalDevice = std::exchange(other.m_physicalDevice, vk::PhysicalDevice());
        m_device = std::exchange(other.m_device, vk::Device());
        m_surface = std::exchange(other.m_surface, vk::SurfaceKHR());
        m_graphicsQueue = std::exchange(other.m_graphicsQueue, vk::Queue());
        m_presentQueue = std::exchange(other.m_presentQueue, vk::Queue());
        m_computeQueue = std::exchange(other.m_computeQueue, vk::Queue());
        m_commandPool = std::exchange(other.m_commandPool, vk::CommandPool());
        m_singleTimeCommandPool = std::exchange(other.m_singleTimeCommandPool, vk::CommandPool());
        m_vmaAllocator = std::exchange(other.m_vmaAllocator, VK_NULL_HANDLE);
        m_window = std::exchange(other.m_window, nullptr);
        m_swapchain = std::move(other.m_swapchain);
        m_queueFamilyIndices = std::exchange(other.m_queueFamilyIndices, VulkanQueueFamilyIndices{});
        m_apiVersion = std::exchange(other.m_apiVersion, VK_API_VERSION_1_3);
        m_deviceName = std::move(other.m_deviceName);
        m_timestampPeriodNs = std::exchange(other.m_timestampPeriodNs, 0.0f);
        m_graphicsTimestampValidBits = std::exchange(other.m_graphicsTimestampValidBits, 0u);
        m_computeTimestampValidBits = std::exchange(other.m_computeTimestampValidBits, 0u);
        m_initialized = std::exchange(other.m_initialized, false);
        m_validationEnabled = std::exchange(other.m_validationEnabled, false);
        m_hasDedicatedComputeQueue = std::exchange(other.m_hasDedicatedComputeQueue, false);
        m_supportsVulkan14 = std::exchange(other.m_supportsVulkan14, false);
        m_supportsRayTracing = std::exchange(other.m_supportsRayTracing, false);
        m_supportsRayTracingPipeline = std::exchange(other.m_supportsRayTracingPipeline, false);
        m_supportsRayTracingMaintenance1 = std::exchange(other.m_supportsRayTracingMaintenance1, false);
        m_supportsRayTracingPositionFetch = std::exchange(other.m_supportsRayTracingPositionFetch, false);
        m_hasHardwareSER = std::exchange(other.m_hasHardwareSER, false);
        m_supportsInvocationReorderExt = std::exchange(other.m_supportsInvocationReorderExt, false);
        m_supportsShaderFloat16 = std::exchange(other.m_supportsShaderFloat16, false);
        m_supportsStorageBuffer16BitAccess = std::exchange(other.m_supportsStorageBuffer16BitAccess, false);
        m_supportsVulkanMemoryModel = std::exchange(other.m_supportsVulkanMemoryModel, false);
        m_supportsOpacityMicromapKHR = std::exchange(other.m_supportsOpacityMicromapKHR, false);
        m_supportsOpacityMicromapEXT = std::exchange(other.m_supportsOpacityMicromapEXT, false);
        m_supportsCooperativeVectorEXT = std::exchange(other.m_supportsCooperativeVectorEXT, false);
        m_supportsCooperativeVectorNV = std::exchange(other.m_supportsCooperativeVectorNV, false);
        m_supportsCooperativeMatrix = std::exchange(other.m_supportsCooperativeMatrix, false);
        m_supportsDescriptorHeap = std::exchange(other.m_supportsDescriptorHeap, false);
        m_shaderGroupHandleSize = std::exchange(other.m_shaderGroupHandleSize, 0u);
        m_shaderGroupHandleAlignment = std::exchange(other.m_shaderGroupHandleAlignment, 0u);
        m_shaderGroupBaseAlignment = std::exchange(other.m_shaderGroupBaseAlignment, 0u);
        m_supportsDynamicRendering = std::exchange(other.m_supportsDynamicRendering, false);
        m_supportsBufferDeviceAddress = std::exchange(other.m_supportsBufferDeviceAddress, false);
        m_supportsFillModeNonSolid = std::exchange(other.m_supportsFillModeNonSolid, false);
        m_supportsDrawIndirectCount = std::exchange(other.m_supportsDrawIndirectCount, false);
        m_supportsMultiDrawIndirect = std::exchange(other.m_supportsMultiDrawIndirect, false);
        m_supportsDrawIndirectFirstInstance = std::exchange(other.m_supportsDrawIndirectFirstInstance, false);
        m_supportsTimelineSemaphore = std::exchange(other.m_supportsTimelineSemaphore, false);
        m_supportsDescriptorIndexing = std::exchange(other.m_supportsDescriptorIndexing, false);
        m_supportsNonUniformSampledImageIndexing = std::exchange(other.m_supportsNonUniformSampledImageIndexing, false);
        m_supportsDescriptorBindingPartiallyBound =
            std::exchange(other.m_supportsDescriptorBindingPartiallyBound, false);
        m_supportsDescriptorBindingSampledImageUpdateAfterBind =
            std::exchange(other.m_supportsDescriptorBindingSampledImageUpdateAfterBind, false);
        m_supportsRuntimeDescriptorArray = std::exchange(other.m_supportsRuntimeDescriptorArray, false);
        m_maxBindlessTextures = std::exchange(other.m_maxBindlessTextures, 256u);
        m_deviceLocalVramBytes = std::exchange(other.m_deviceLocalVramBytes, 0ull);
        m_framebufferResized = std::exchange(other.m_framebufferResized, false);
        m_elapsedTime = std::exchange(other.m_elapsedTime, 0.0f);
        m_debugMessenger = std::exchange(other.m_debugMessenger, VK_NULL_HANDLE);
        m_debugState = std::move(other.m_debugState);
        m_runtimeState = std::move(other.m_runtimeState);
        m_singleTimeCmdMutex = std::move(other.m_singleTimeCmdMutex);
        m_graphicsQueueMutex = std::move(other.m_graphicsQueueMutex);
    }
    return *this;
}

uint32_t VulkanContext::getValidationErrorCount() const {
    return m_debugState ? m_debugState->errorCount.load(std::memory_order_relaxed) : 0u;
}

void VulkanContext::resetValidationErrorCount() {
    if (m_debugState) {
        m_debugState->errorCount.store(0u, std::memory_order_relaxed);
    }
}

bool VulkanContext::isDeviceLost() const noexcept {
    return m_runtimeState && m_runtimeState->deviceLost.load(std::memory_order_acquire);
}

void VulkanContext::markDeviceLost(const char* reason) const noexcept {
    if (!m_runtimeState) {
        return;
    }
    const bool alreadyLost = m_runtimeState->deviceLost.exchange(true, std::memory_order_acq_rel);
    if (!alreadyLost) {
        SPDLOG_CRITICAL("VulkanContext: VK_ERROR_DEVICE_LOST latched at {} — halting GPU work for clean shutdown",
                        reason ? reason : "<unknown>");
        if (auto logger = spdlog::default_logger()) {
            logger->flush();
        }
    }
}

bool VulkanContext::checkDeviceLost(vk::Result res, const char* site) const noexcept {
    if (res == vk::Result::eErrorDeviceLost) {
        markDeviceLost(site);
        return true;
    }
    return false;
}

bool VulkanContext::checkDeviceLost(VkResult res, const char* site) const noexcept {
    if (res == VK_ERROR_DEVICE_LOST) {
        markDeviceLost(site);
        return true;
    }
    return false;
}

vk::Result VulkanContext::waitForFenceBounded(vk::Fence fence, bool isSingleTime, const char* site) const {
    if (!m_device || !fence || isDeviceLost()) {
        return vk::Result::eErrorDeviceLost;
    }

    const double ceilingSec = resolveFenceTimeoutSeconds(m_validationEnabled);
    const VkDevice rawDev = static_cast<VkDevice>(m_device);
    const VkFence rawFence = static_cast<VkFence>(fence);
    const auto start = std::chrono::steady_clock::now();

    while (true) {
        const double elapsedBefore = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const double remainingSec = std::max(0.0, ceilingSec - elapsedBefore);
        const double sliceSec = std::min(10.0, std::max(remainingSec, 0.001));
        const uint64_t sliceNs = std::max<uint64_t>(static_cast<uint64_t>(sliceSec * 1e9), 1'000'000ull);

        const VkResult rawRes = vkWaitForFences(rawDev, 1u, &rawFence, VK_TRUE, sliceNs);
        if (rawRes == VK_SUCCESS) {
            return vk::Result::eSuccess;
        }
        if (rawRes == VK_ERROR_DEVICE_LOST) {
            markDeviceLost(site ? site : "waitForFenceBounded");
            return vk::Result::eErrorDeviceLost;
        }
        if (rawRes == VK_TIMEOUT) {
            const double elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            if (elapsedSec >= ceilingSec) {
                if (m_runtimeState) {
                    m_runtimeState->fenceTimeoutCount.fetch_add(1u, std::memory_order_relaxed);
                }
                SPDLOG_CRITICAL("VulkanContext::waitForFenceBounded: Timed out after {:.1f}s (limit {:.1f}s) at {} "
                                "(singleTime={}) — latching device lost",
                                elapsedSec, ceilingSec, site ? site : "<unknown>", isSingleTime);
                markDeviceLost(site ? site : "waitForFenceBounded timeout");
                return vk::Result::eTimeout;
            }
            SPDLOG_WARN("VulkanContext::waitForFenceBounded: Waiting {:.1f}s / {:.1f}s at {} (singleTime={})",
                        elapsedSec, ceilingSec, site ? site : "<unknown>", isSingleTime);
            if (auto logger = spdlog::default_logger()) {
                logger->flush();
            }
            continue;
        }
        SPDLOG_ERROR("VulkanContext::waitForFenceBounded: vkWaitForFences failed with VkResult {} at {}",
                     static_cast<int>(rawRes), site ? site : "<unknown>");
        return static_cast<vk::Result>(rawRes);
    }
}

vk::Result VulkanContext::waitForTimelineSemaphoreBounded(vk::Semaphore semaphore, uint64_t value,
                                                          const char* site) const {
    if (!m_device || !semaphore || isDeviceLost()) {
        return vk::Result::eErrorDeviceLost;
    }

    const double ceilingSec = resolveFenceTimeoutSeconds(m_validationEnabled);
    const VkDevice rawDev = static_cast<VkDevice>(m_device);
    const VkSemaphore rawSem = static_cast<VkSemaphore>(semaphore);
    const auto start = std::chrono::steady_clock::now();

    VkSemaphoreWaitInfo waitInfo{};
    waitInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
    waitInfo.semaphoreCount = 1u;
    waitInfo.pSemaphores = &rawSem;
    waitInfo.pValues = &value;

    while (true) {
        const double elapsedBefore = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const double remainingSec = std::max(0.0, ceilingSec - elapsedBefore);
        const double sliceSec = std::min(10.0, std::max(remainingSec, 0.001));
        const uint64_t sliceNs = std::max<uint64_t>(static_cast<uint64_t>(sliceSec * 1e9), 1'000'000ull);

        const VkResult rawRes = vkWaitSemaphores(rawDev, &waitInfo, sliceNs);
        if (rawRes == VK_SUCCESS) {
            return vk::Result::eSuccess;
        }
        if (rawRes == VK_ERROR_DEVICE_LOST) {
            markDeviceLost(site ? site : "waitForTimelineSemaphoreBounded");
            return vk::Result::eErrorDeviceLost;
        }
        if (rawRes == VK_TIMEOUT) {
            const double elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            if (elapsedSec >= ceilingSec) {
                if (m_runtimeState) {
                    m_runtimeState->fenceTimeoutCount.fetch_add(1u, std::memory_order_relaxed);
                }
                SPDLOG_CRITICAL("VulkanContext::waitForTimelineSemaphoreBounded: Timed out after {:.1f}s (limit "
                                "{:.1f}s) at {} (value={}) — latching device lost",
                                elapsedSec, ceilingSec, site ? site : "<unknown>", value);
                markDeviceLost(site ? site : "waitForTimelineSemaphoreBounded timeout");
                return vk::Result::eTimeout;
            }
            SPDLOG_WARN("VulkanContext::waitForTimelineSemaphoreBounded: Waiting {:.1f}s / {:.1f}s at {} (value={})",
                        elapsedSec, ceilingSec, site ? site : "<unknown>", value);
            if (auto logger = spdlog::default_logger()) {
                logger->flush();
            }
            continue;
        }
        SPDLOG_ERROR("VulkanContext::waitForTimelineSemaphoreBounded: vkWaitSemaphores failed with VkResult {} at {}",
                     static_cast<int>(rawRes), site ? site : "<unknown>");
        return static_cast<vk::Result>(rawRes);
    }
}

uint64_t VulkanContext::getWaitIdleCount() const noexcept {
    return m_runtimeState ? m_runtimeState->waitIdleCount.load(std::memory_order_relaxed) : 0ull;
}

uint64_t VulkanContext::getSingleTimeSubmitCount() const noexcept {
    return m_runtimeState ? m_runtimeState->singleTimeSubmitCount.load(std::memory_order_relaxed) : 0ull;
}

uint64_t VulkanContext::getGraphicsSubmitCount() const noexcept {
    return m_runtimeState ? m_runtimeState->graphicsSubmitCount.load(std::memory_order_relaxed) : 0ull;
}

uint64_t VulkanContext::getFenceTimeoutCount() const noexcept {
    return m_runtimeState ? m_runtimeState->fenceTimeoutCount.load(std::memory_order_relaxed) : 0ull;
}

void VulkanContext::waitIdle() const {
    if (!m_device || isDeviceLost()) {
        return;
    }
    if (m_runtimeState) {
        m_runtimeState->waitIdleCount.fetch_add(1u, std::memory_order_relaxed);
    }
    std::unique_lock<std::mutex> queueLock;
    if (m_graphicsQueueMutex) {
        queueLock = std::unique_lock<std::mutex>(*m_graphicsQueueMutex);
    }
    VkResult res = vkDeviceWaitIdle(static_cast<VkDevice>(m_device));
    if (res != VK_SUCCESS) {
        if (!checkDeviceLost(res, "VulkanContext::waitIdle")) {
            SPDLOG_WARN("VulkanContext::waitIdle failed with VkResult {}", static_cast<int>(res));
        }
    }
}

void VulkanContext::waitIdleForShutdown() const noexcept {
    if (!m_device) {
        return;
    }
    if (getFenceTimeoutCount() > 0u) {
        SPDLOG_WARN("VulkanContext::waitIdleForShutdown: Skipping vkDeviceWaitIdle after bounded fence timeout");
        return;
    }
    const bool alreadyLost = isDeviceLost();
    if (!alreadyLost && m_runtimeState) {
        m_runtimeState->waitIdleCount.fetch_add(1u, std::memory_order_relaxed);
    }
    std::unique_lock<std::mutex> queueLock;
    if (m_graphicsQueueMutex) {
        queueLock = std::unique_lock<std::mutex>(*m_graphicsQueueMutex);
    }
    const VkResult res = vkDeviceWaitIdle(static_cast<VkDevice>(m_device));
    if (res != VK_SUCCESS && res != VK_ERROR_DEVICE_LOST) {
        SPDLOG_WARN("VulkanContext::waitIdleForShutdown failed with VkResult {}", static_cast<int>(res));
    }
}

bool VulkanContext::initialize(GLFWwindow* window, bool enableValidationLayers) {
    if (m_initialized) {
        return false;
    }

    if (!window) {
        SPDLOG_ERROR("VulkanContext::initialize: window is null");
        return false;
    }

    if (!m_debugState) {
        m_debugState = std::make_unique<DebugCallbackState>();
    }
    if (!m_runtimeState) {
        m_runtimeState = std::make_unique<RuntimeState>();
    } else {
        m_runtimeState->deviceLost.store(false, std::memory_order_release);
        m_runtimeState->waitIdleCount.store(0u, std::memory_order_relaxed);
        m_runtimeState->singleTimeSubmitCount.store(0u, std::memory_order_relaxed);
        m_runtimeState->graphicsSubmitCount.store(0u, std::memory_order_relaxed);
        m_runtimeState->fenceTimeoutCount.store(0u, std::memory_order_relaxed);
    }
    if (!m_singleTimeCmdMutex) {
        m_singleTimeCmdMutex = std::make_unique<std::mutex>();
    }
    if (!m_graphicsQueueMutex) {
        m_graphicsQueueMutex = std::make_unique<std::mutex>();
    }
    resetValidationErrorCount();
    m_window = window;

    if (!createInstance(enableValidationLayers)) {
        shutdown();
        return false;
    }

    if (m_validationEnabled && !setupDebugMessenger()) {
        SPDLOG_WARN("VulkanContext: Failed to create VkDebugUtilsMessengerEXT");
    }

    if (!createSurface(window)) {
        shutdown();
        return false;
    }

    if (!pickPhysicalDevice()) {
        shutdown();
        return false;
    }

    if (!createLogicalDevice()) {
        shutdown();
        return false;
    }

    if (!createCommandPool()) {
        shutdown();
        return false;
    }

    if (!createVmaAllocator()) {
        shutdown();
        return false;
    }

    // Query actual framebuffer pixel dimensions (HiDPI-safe)
    int fbWidth = 0;
    int fbHeight = 0;
    glfwGetFramebufferSize(window, &fbWidth, &fbHeight);
    if (fbWidth <= 0 || fbHeight <= 0) {
        glfwGetWindowSize(window, &fbWidth, &fbHeight);
    }
    vk::Extent2D extent{static_cast<uint32_t>(std::max(1, fbWidth)), static_cast<uint32_t>(std::max(1, fbHeight))};

    if (!m_swapchain.create(*this, extent)) {
        shutdown();
        return false;
    }

    m_initialized = true;
    return true;
}

void VulkanContext::shutdown() noexcept {
    if (m_device) {
        waitIdleForShutdown();

        // Destroy swapchain before VMA allocator (swapchain depth image uses VMA)
        m_swapchain.cleanup(*this);

        if (m_singleTimeCommandPool) {
            m_device.destroyCommandPool(m_singleTimeCommandPool);
            m_singleTimeCommandPool = vk::CommandPool();
        }

        if (m_commandPool) {
            m_device.destroyCommandPool(m_commandPool);
            m_commandPool = vk::CommandPool();
        }

        if (m_vmaAllocator != VK_NULL_HANDLE) {
            vmaDestroyAllocator(m_vmaAllocator);
            m_vmaAllocator = VK_NULL_HANDLE;
        }

        m_device.destroy();
        m_device = vk::Device();
    }

    if (m_surface && m_instance) {
        m_instance.destroySurfaceKHR(m_surface);
        m_surface = vk::SurfaceKHR();
    }

    if (m_debugMessenger != VK_NULL_HANDLE && m_instance) {
        auto destroyFn = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            m_instance.getProcAddr("vkDestroyDebugUtilsMessengerEXT"));
        if (destroyFn) {
            destroyFn(static_cast<VkInstance>(m_instance), m_debugMessenger, nullptr);
        }
        m_debugMessenger = VK_NULL_HANDLE;
    }

    if (m_instance) {
        m_instance.destroy();
        m_instance = vk::Instance();
    }

    m_physicalDevice = vk::PhysicalDevice();
    m_graphicsQueue = vk::Queue();
    m_presentQueue = vk::Queue();
    m_computeQueue = vk::Queue();
    m_queueFamilyIndices = VulkanQueueFamilyIndices{};
    m_window = nullptr;
    m_apiVersion = VK_API_VERSION_1_3;
    m_deviceName.clear();
    m_timestampPeriodNs = 0.0f;
    m_graphicsTimestampValidBits = 0u;
    m_computeTimestampValidBits = 0u;
    m_validationEnabled = false;
    m_hasDedicatedComputeQueue = false;
    m_supportsVulkan14 = false;
    m_supportsRayTracing = false;
    m_supportsRayTracingPipeline = false;
    m_supportsRayTracingMaintenance1 = false;
    m_supportsRayTracingPositionFetch = false;
    m_hasHardwareSER = false;
    m_supportsInvocationReorderExt = false;
    m_supportsShaderFloat16 = false;
    m_supportsStorageBuffer16BitAccess = false;
    m_supportsVulkanMemoryModel = false;
    m_supportsOpacityMicromapKHR = false;
    m_supportsOpacityMicromapEXT = false;
    m_supportsCooperativeVectorEXT = false;
    m_supportsCooperativeVectorNV = false;
    m_supportsCooperativeMatrix = false;
    m_supportsDescriptorHeap = false;
    m_shaderGroupHandleSize = 0u;
    m_shaderGroupHandleAlignment = 0u;
    m_shaderGroupBaseAlignment = 0u;
    m_supportsDynamicRendering = false;
    m_supportsBufferDeviceAddress = false;
    m_supportsFillModeNonSolid = false;
    m_supportsDrawIndirectCount = false;
    m_supportsMultiDrawIndirect = false;
    m_supportsDrawIndirectFirstInstance = false;
    m_supportsTimelineSemaphore = false;
    m_supportsDescriptorIndexing = false;
    m_supportsNonUniformSampledImageIndexing = false;
    m_supportsDescriptorBindingPartiallyBound = false;
    m_supportsDescriptorBindingSampledImageUpdateAfterBind = false;
    m_supportsRuntimeDescriptorArray = false;
    m_maxBindlessTextures = 256u;
    m_deviceLocalVramBytes = 0ull;
    m_framebufferResized = false;
    m_initialized = false;
    if (m_runtimeState) {
        m_runtimeState->deviceLost.store(false, std::memory_order_release);
    }
}

bool VulkanContext::createInstance(bool enableValidationLayers) {
    // Query loader-supported instance API version
    uint32_t loaderVersion = VK_API_VERSION_1_0;
    vk::Result verRes = vk::enumerateInstanceVersion(&loaderVersion);
    if (verRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("VulkanContext: vkEnumerateInstanceVersion failed: {}", vk::to_string(verRes));
        return false;
    }

    if (loaderVersion < VK_API_VERSION_1_3) {
        SPDLOG_ERROR("VulkanContext: Vulkan 1.3+ required, loader only reports {}.{}.{}",
                     VK_API_VERSION_MAJOR(loaderVersion), VK_API_VERSION_MINOR(loaderVersion),
                     VK_API_VERSION_PATCH(loaderVersion));
        return false;
    }

    // Negotiate up to Vulkan 1.4 if loader supports it, otherwise Vulkan 1.3
    uint32_t targetApiVersion = (loaderVersion >= VK_API_VERSION_1_4) ? VK_API_VERSION_1_4 : VK_API_VERSION_1_3;

    // Gate validation layers on compile-time macro + runtime flag + layer/extension availability
    bool wantValidation = false;
#ifdef USD_VULKAN_ENGINE_VALIDATION
    wantValidation = enableValidationLayers;
#else
    (void)enableValidationLayers;
#endif

    std::vector<const char*> layers;
    std::vector<const char*> extensions;

    uint32_t glfwExtensionCount = 0;
    const char** glfwExtensions = glfwGetRequiredInstanceExtensions(&glfwExtensionCount);
    if (!glfwExtensions || glfwExtensionCount == 0) {
        SPDLOG_ERROR("VulkanContext: glfwGetRequiredInstanceExtensions failed");
        return false;
    }
    extensions.assign(glfwExtensions, glfwExtensions + glfwExtensionCount);

    // Query available instance extensions once (for debug_utils & macOS/MoltenVK portability)
    std::set<std::string> availableInstanceExts;
    {
        uint32_t extCount = 0;
        vk::Result extRes = vk::enumerateInstanceExtensionProperties(nullptr, &extCount, nullptr);
        if (extRes == vk::Result::eSuccess && extCount > 0) {
            std::vector<vk::ExtensionProperties> availableExts(extCount);
            extRes = vk::enumerateInstanceExtensionProperties(nullptr, &extCount, availableExts.data());
            if (extRes == vk::Result::eSuccess) {
                for (const auto& ep : availableExts) {
                    availableInstanceExts.emplace(ep.extensionName.data());
                }
            }
        }
    }

#ifdef __APPLE__
    bool enablePortabilityEnumeration = false;
#ifdef VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME
    if (availableInstanceExts.count(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME) > 0) {
        extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        enablePortabilityEnumeration = true;
    }
#endif
#ifdef VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME
    if (availableInstanceExts.count(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME) > 0) {
        extensions.push_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
    }
#endif
#endif

    m_validationEnabled = false;
    bool hasDebugUtils = false;
    if (wantValidation) {
        // Query instance layers
        uint32_t layerCount = 0;
        vk::Result layerRes = vk::enumerateInstanceLayerProperties(&layerCount, nullptr);
        std::vector<vk::LayerProperties> availableLayers(layerCount);
        if (layerRes == vk::Result::eSuccess && layerCount > 0) {
            layerRes = vk::enumerateInstanceLayerProperties(&layerCount, availableLayers.data());
        }

        bool hasValidationLayer = false;
        uint32_t validationLayerSpecVersion = VK_API_VERSION_1_3;
        if (layerRes == vk::Result::eSuccess) {
            for (const auto& lp : availableLayers) {
                if (std::strcmp(lp.layerName.data(), kValidationLayerName) == 0) {
                    hasValidationLayer = true;
                    validationLayerSpecVersion = lp.specVersion;
                    break;
                }
            }
        }

        hasDebugUtils = availableInstanceExts.count(VK_EXT_DEBUG_UTILS_EXTENSION_NAME) > 0;

        if (hasValidationLayer) {
            layers.push_back(kValidationLayerName);
            m_validationEnabled = true;

            // Clamp instance API version to validation layer's supported major.minor
            // (e.g., Vulkan SDK 1.3.290 validation layer on Vulkan 1.4 loader)
            uint32_t layerMajorMinor = stripPatchVersion(validationLayerSpecVersion);
            if (layerMajorMinor >= VK_API_VERSION_1_3 && layerMajorMinor < targetApiVersion) {
                SPDLOG_INFO("VulkanContext: Clamping instance API version from {}.{} to {}.{} "
                            "to match {} ({}.{}.{})",
                            VK_API_VERSION_MAJOR(targetApiVersion), VK_API_VERSION_MINOR(targetApiVersion),
                            VK_API_VERSION_MAJOR(layerMajorMinor), VK_API_VERSION_MINOR(layerMajorMinor),
                            kValidationLayerName, VK_API_VERSION_MAJOR(validationLayerSpecVersion),
                            VK_API_VERSION_MINOR(validationLayerSpecVersion),
                            VK_API_VERSION_PATCH(validationLayerSpecVersion));
                targetApiVersion = layerMajorMinor;
            }

            if (hasDebugUtils) {
                extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
            }
        } else {
            SPDLOG_WARN("VulkanContext: {} requested but not installed; continuing without validation",
                        kValidationLayerName);
        }
    }

    m_apiVersion = targetApiVersion;

    vk::ApplicationInfo appInfo{};
    appInfo.setPApplicationName("USD Vulkan Engine");
    appInfo.setApplicationVersion(VK_MAKE_API_VERSION(0, 0, 2, 0));
    appInfo.setPEngineName("USD Vulkan Engine");
    appInfo.setEngineVersion(VK_MAKE_API_VERSION(0, 0, 2, 0));
    appInfo.setApiVersion(m_apiVersion);

    vk::InstanceCreateInfo createInfo{};
#ifdef __APPLE__
    if (enablePortabilityEnumeration) {
        createInfo.flags |= vk::InstanceCreateFlagBits::eEnumeratePortabilityKHR;
    }
#endif
    createInfo.setPApplicationInfo(&appInfo);
    createInfo.setEnabledLayerCount(static_cast<uint32_t>(layers.size()));
    createInfo.setPpEnabledLayerNames(layers.empty() ? nullptr : layers.data());
    createInfo.setEnabledExtensionCount(static_cast<uint32_t>(extensions.size()));
    createInfo.setPpEnabledExtensionNames(extensions.data());

    VkDebugUtilsMessengerCreateInfoEXT debugCreateInfo{};
    if (m_validationEnabled && hasDebugUtils) {
        debugCreateInfo = makeDebugMessengerCreateInfo(&m_debugState->errorCount);
        createInfo.setPNext(&debugCreateInfo);
    }

    vk::Result result = vk::createInstance(&createInfo, nullptr, &m_instance);
    if (result != vk::Result::eSuccess) {
        SPDLOG_ERROR("VulkanContext: vkCreateInstance failed: {}", vk::to_string(result));
        return false;
    }

    SPDLOG_INFO("VulkanContext: Created Vulkan {}.{} instance (validation={})", VK_API_VERSION_MAJOR(m_apiVersion),
                VK_API_VERSION_MINOR(m_apiVersion), m_validationEnabled ? "ON" : "OFF");
    return true;
}

bool VulkanContext::setupDebugMessenger() {
    auto createFn =
        reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(m_instance.getProcAddr("vkCreateDebugUtilsMessengerEXT"));
    if (!createFn) {
        return false;
    }

    VkDebugUtilsMessengerCreateInfoEXT info = makeDebugMessengerCreateInfo(&m_debugState->errorCount);
    VkResult res = createFn(static_cast<VkInstance>(m_instance), &info, nullptr, &m_debugMessenger);
    return res == VK_SUCCESS;
}

bool VulkanContext::createSurface(GLFWwindow* window) {
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkResult res = glfwCreateWindowSurface(static_cast<VkInstance>(m_instance), window, nullptr, &surface);
    if (res != VK_SUCCESS) {
        SPDLOG_ERROR("VulkanContext: glfwCreateWindowSurface failed: {}", static_cast<int>(res));
        return false;
    }
    m_surface = vk::SurfaceKHR(surface);
    return true;
}

VulkanQueueFamilyIndices VulkanContext::findQueueFamilies(vk::PhysicalDevice device) const {
    VulkanQueueFamilyIndices indices{};

    uint32_t queueFamilyCount = 0;
    device.getQueueFamilyProperties(&queueFamilyCount, nullptr);
    if (queueFamilyCount == 0) {
        return indices;
    }

    std::vector<vk::QueueFamilyProperties> queueFamilies(queueFamilyCount);
    device.getQueueFamilyProperties(&queueFamilyCount, queueFamilies.data());

    bool foundCombinedGraphicsPresent = false;
    std::optional<uint32_t> dedicatedComputeFamily;
    std::optional<uint32_t> fallbackComputeFamily;

    for (uint32_t i = 0; i < queueFamilyCount; ++i) {
        const vk::QueueFlags flags = queueFamilies[i].queueFlags;
        const bool hasGraphics = static_cast<bool>(flags & vk::QueueFlagBits::eGraphics);
        const bool hasCompute = static_cast<bool>(flags & vk::QueueFlagBits::eCompute);

        vk::Bool32 presentSupport = VK_FALSE;
        vk::Result res = device.getSurfaceSupportKHR(i, m_surface, &presentSupport);
        const bool hasPresent = (res == vk::Result::eSuccess) && (presentSupport == VK_TRUE);

        // Prefer a single queue family that supports both graphics and present,
        // but continue scanning all queue families to discover a dedicated async compute family.
        if (hasGraphics && hasPresent && !foundCombinedGraphicsPresent) {
            indices.graphicsFamily = i;
            indices.presentFamily = i;
            foundCombinedGraphicsPresent = true;
        } else {
            if (hasGraphics && !indices.graphicsFamily.has_value()) {
                indices.graphicsFamily = i;
            }
            if (hasPresent && !indices.presentFamily.has_value()) {
                indices.presentFamily = i;
            }
        }

        // Dedicated async compute queue family: eCompute without eGraphics
        if (hasCompute && !hasGraphics && !dedicatedComputeFamily.has_value()) {
            dedicatedComputeFamily = i;
        }
        if (hasCompute && !fallbackComputeFamily.has_value()) {
            fallbackComputeFamily = i;
        }
    }

    if (dedicatedComputeFamily.has_value()) {
        indices.computeFamily = dedicatedComputeFamily;
        indices.hasDedicatedCompute = true;
    } else if (indices.graphicsFamily.has_value() &&
               static_cast<bool>(queueFamilies[indices.graphicsFamily.value()].queueFlags &
                                 vk::QueueFlagBits::eCompute)) {
        indices.computeFamily = indices.graphicsFamily;
        indices.hasDedicatedCompute = false;
    } else if (fallbackComputeFamily.has_value()) {
        indices.computeFamily = fallbackComputeFamily;
        indices.hasDedicatedCompute = false;
    }

    return indices;
}

bool VulkanContext::checkDeviceExtensionSupport(vk::PhysicalDevice device,
                                                std::span<const char* const> requiredExtensions) const {
    std::set<std::string> availableExtensions;
    if (!queryAvailableDeviceExtensions(device, availableExtensions)) {
        return false;
    }

    for (const char* req : requiredExtensions) {
        if (availableExtensions.find(req) == availableExtensions.end()) {
            return false;
        }
    }
    return true;
}

bool VulkanContext::pickPhysicalDevice() {
    uint32_t deviceCount = 0;
    vk::Result res = m_instance.enumeratePhysicalDevices(&deviceCount, nullptr);
    if (res != vk::Result::eSuccess || deviceCount == 0) {
        SPDLOG_ERROR("VulkanContext: No Vulkan physical devices found");
        return false;
    }

    std::vector<vk::PhysicalDevice> devices(deviceCount);
    res = m_instance.enumeratePhysicalDevices(&deviceCount, devices.data());
    if (res != vk::Result::eSuccess) {
        SPDLOG_ERROR("VulkanContext: enumeratePhysicalDevices failed: {}", vk::to_string(res));
        return false;
    }

    vk::PhysicalDevice bestDevice;
    VulkanQueueFamilyIndices bestIndices{};
    uint32_t bestApiVersion = VK_API_VERSION_1_3;
    int64_t bestScore = -1;

    for (const auto& device : devices) {
        vk::PhysicalDeviceProperties props = device.getProperties();

        // Minimum Vulkan 1.3 device required
        if (props.apiVersion < VK_API_VERSION_1_3) {
            SPDLOG_DEBUG("VulkanContext: Skipping {} (Vulkan {}.{}.{} < 1.3)", props.deviceName.data(),
                         VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
                         VK_API_VERSION_PATCH(props.apiVersion));
            continue;
        }

        // Deferred 6-MRT G-Buffer (incl. R32G32_UINT Object/Prim ID) requires >= 6 color attachments
        if (props.limits.maxColorAttachments < 6u) {
            SPDLOG_WARN("VulkanContext: Skipping {} (maxColorAttachments={} < 6 required for 6-MRT G-Buffer)",
                        props.deviceName.data(), props.limits.maxColorAttachments);
            continue;
        }

        // Fresh queue family lookup per candidate device
        VulkanQueueFamilyIndices candidateIndices = findQueueFamilies(device);
        if (!candidateIndices.isComplete()) {
            continue;
        }

        if (!checkDeviceExtensionSupport(device, s_requiredDeviceExtensions)) {
            continue;
        }

        // Verify swapchain surface adequacy
        std::vector<vk::SurfaceFormatKHR> formats;
        std::vector<vk::PresentModeKHR> presentModes;
        try {
            formats = device.getSurfaceFormatsKHR(m_surface);
            presentModes = device.getSurfacePresentModesKHR(m_surface);
        } catch (const vk::SystemError&) {
            continue;
        }
        if (formats.empty() || presentModes.empty()) {
            continue;
        }

        // Score candidate: discrete GPU (e.g. RTX 3080) strongly ranked above CPU llvmpipe
        int64_t score = 0;
        switch (props.deviceType) {
        case vk::PhysicalDeviceType::eDiscreteGpu: score += 10000; break;
        case vk::PhysicalDeviceType::eIntegratedGpu: score += 2000; break;
        case vk::PhysicalDeviceType::eVirtualGpu: score += 500; break;
        case vk::PhysicalDeviceType::eCpu: score += 100; break;
        default: score += 50; break;
        }

        // Query extensions & features for ranking
        std::set<std::string> availExts;
        queryAvailableDeviceExtensions(device, availExts);

        const bool hasAS = availExts.count(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) > 0;
        const bool hasDHO = availExts.count(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME) > 0;
        const bool hasRQ = availExts.count(VK_KHR_RAY_QUERY_EXTENSION_NAME) > 0;

        vk::PhysicalDeviceFeatures2 features2{};
        vk::PhysicalDeviceVulkan12Features vk12{};
        vk::PhysicalDeviceVulkan13Features vk13{};
        vk::PhysicalDeviceAccelerationStructureFeaturesKHR asFeatures{};
        vk::PhysicalDeviceRayQueryFeaturesKHR rqFeatures{};

        features2.pNext = &vk12;
        vk12.pNext = &vk13;
        void** tail = &vk13.pNext;
        if (hasAS) {
            *tail = &asFeatures;
            tail = &asFeatures.pNext;
        }
        if (hasRQ) {
            *tail = &rqFeatures;
        }

        device.getFeatures2(&features2);

        const bool isCpuDevice = (props.deviceType == vk::PhysicalDeviceType::eCpu);
        const bool allowCpuRT = isEnvFlagEnabled("USD_VK_ALLOW_CPU_RT");
        if ((!isCpuDevice || allowCpuRT) && hasAS && hasDHO && hasRQ && vk12.bufferDeviceAddress &&
            asFeatures.accelerationStructure && rqFeatures.rayQuery) {
            score += 3000;
        }
        if (vk13.dynamicRendering && vk13.synchronization2) {
            score += 500;
        }
        if (features2.features.fillModeNonSolid) {
            score += 100;
        }
        score += static_cast<int64_t>(props.limits.maxImageDimension2D / 1024);

        if (score > bestScore) {
            bestScore = score;
            bestDevice = device;
            bestIndices = candidateIndices;
            bestApiVersion = std::min(m_apiVersion, stripPatchVersion(props.apiVersion));
        }
    }

    if (!bestDevice || !bestIndices.isComplete()) {
        SPDLOG_ERROR("VulkanContext: No suitable Vulkan 1.3+ GPU found");
        return false;
    }

    m_physicalDevice = bestDevice;
    m_queueFamilyIndices = bestIndices;
    m_apiVersion = std::max(VK_API_VERSION_1_3, bestApiVersion);

    vk::PhysicalDeviceProperties chosenProps = m_physicalDevice.getProperties();
    m_deviceName = chosenProps.deviceName.data();
    SPDLOG_INFO("VulkanContext: Selected GPU '{}' (device Vulkan {}.{}.{}, active API {}.{})", m_deviceName,
                VK_API_VERSION_MAJOR(chosenProps.apiVersion), VK_API_VERSION_MINOR(chosenProps.apiVersion),
                VK_API_VERSION_PATCH(chosenProps.apiVersion), VK_API_VERSION_MAJOR(m_apiVersion),
                VK_API_VERSION_MINOR(m_apiVersion));
    return true;
}

bool VulkanContext::createLogicalDevice() {
    if (!m_queueFamilyIndices.graphicsFamily.has_value() || !m_queueFamilyIndices.presentFamily.has_value()) {
        SPDLOG_ERROR("VulkanContext::createLogicalDevice: Incomplete queue family indices");
        return false;
    }

    const uint32_t graphicsFamily = m_queueFamilyIndices.graphicsFamily.value();
    const uint32_t presentFamily = m_queueFamilyIndices.presentFamily.value();

    std::vector<vk::DeviceQueueCreateInfo> queueCreateInfos;
    std::set<uint32_t> uniqueQueueFamilies = {graphicsFamily, presentFamily};
    if (m_queueFamilyIndices.computeFamily.has_value()) {
        uniqueQueueFamilies.insert(m_queueFamilyIndices.computeFamily.value());
    }

    float queuePriority = 1.0f;
    for (uint32_t queueFamily : uniqueQueueFamilies) {
        vk::DeviceQueueCreateInfo queueCreateInfo{};
        queueCreateInfo.setQueueFamilyIndex(queueFamily);
        queueCreateInfo.setQueueCount(1);
        queueCreateInfo.setPQueuePriorities(&queuePriority);
        queueCreateInfos.push_back(queueCreateInfo);
    }

    // Query supported extensions and features via vk::PhysicalDeviceFeatures2 chain
    std::set<std::string> availExts;
    if (!queryAvailableDeviceExtensions(m_physicalDevice, availExts)) {
        SPDLOG_ERROR("VulkanContext: Failed to enumerate device extensions");
        return false;
    }

    const bool hasAS = availExts.count(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) > 0;
    const bool hasDHO = availExts.count(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME) > 0;
    const bool hasRQ = availExts.count(VK_KHR_RAY_QUERY_EXTENSION_NAME) > 0;
#ifdef VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME
    const bool hasRTPipelineExt = availExts.count(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME) > 0;
#else
    const bool hasRTPipelineExt = false;
#endif
#ifdef VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME
    const bool hasRTMaint1Ext = availExts.count(VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME) > 0;
#else
    const bool hasRTMaint1Ext = false;
#endif
#ifdef VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME
    const bool hasRTPosFetchExt = availExts.count(VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME) > 0;
#else
    const bool hasRTPosFetchExt = false;
#endif
#ifdef VK_EXT_RAY_TRACING_INVOCATION_REORDER_EXTENSION_NAME
    const bool hasSERExt = availExts.count(VK_EXT_RAY_TRACING_INVOCATION_REORDER_EXTENSION_NAME) > 0;
#else
    const bool hasSERExt = false;
#endif
#ifdef VK_KHR_OPACITY_MICROMAP_EXTENSION_NAME
    const bool hasOmmKhrExt = availExts.count(VK_KHR_OPACITY_MICROMAP_EXTENSION_NAME) > 0;
#else
    const bool hasOmmKhrExt = false;
#endif
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
    const bool hasOmmExtExt = availExts.count(VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME) > 0;
#else
    const bool hasOmmExtExt = false;
#endif
#ifdef VK_EXT_COOPERATIVE_VECTOR_EXTENSION_NAME
    const bool hasCoopVecExtExt = availExts.count(VK_EXT_COOPERATIVE_VECTOR_EXTENSION_NAME) > 0;
#else
    const bool hasCoopVecExtExt = false;
#endif
#ifdef VK_NV_COOPERATIVE_VECTOR_EXTENSION_NAME
    const bool hasCoopVecNvExt = availExts.count(VK_NV_COOPERATIVE_VECTOR_EXTENSION_NAME) > 0;
#else
    const bool hasCoopVecNvExt = false;
#endif
#ifdef VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME
    const bool hasCoopMatExt = availExts.count(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME) > 0;
#else
    const bool hasCoopMatExt = false;
#endif
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
    const bool hasDescHeapExt = availExts.count(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME) > 0;
#else
    const bool hasDescHeapExt = false;
#endif

    vk::PhysicalDeviceFeatures2 supportedFeatures2{};
    vk::PhysicalDeviceVulkan11Features supportedVk11{};
    vk::PhysicalDeviceVulkan12Features supportedVk12{};
    vk::PhysicalDeviceVulkan13Features supportedVk13{};
#ifdef VK_API_VERSION_1_4
    const bool deviceApi14 = (m_apiVersion >= VK_API_VERSION_1_4);
    VkPhysicalDeviceVulkan14Features supportedVk14{};
    supportedVk14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES;
#else
    const bool deviceApi14 = false;
#endif
    vk::PhysicalDeviceAccelerationStructureFeaturesKHR supportedAS{};
    vk::PhysicalDeviceRayQueryFeaturesKHR supportedRQ{};
#ifdef VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME
    VkPhysicalDeviceRayTracingPipelineFeaturesKHR supportedRTPipeline{};
    supportedRTPipeline.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
#endif
#ifdef VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME
    VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR supportedRTMaint1{};
    supportedRTMaint1.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR;
#endif
#ifdef VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME
    VkPhysicalDeviceRayTracingPositionFetchFeaturesKHR supportedRTPosFetch{};
    supportedRTPosFetch.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_POSITION_FETCH_FEATURES_KHR;
#endif
#ifdef VK_EXT_RAY_TRACING_INVOCATION_REORDER_EXTENSION_NAME
    VkPhysicalDeviceRayTracingInvocationReorderFeaturesEXT supportedSER{};
    supportedSER.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_INVOCATION_REORDER_FEATURES_EXT;
#endif
#ifdef VK_KHR_OPACITY_MICROMAP_EXTENSION_NAME
    VkPhysicalDeviceOpacityMicromapFeaturesKHR supportedOmmKhr{};
    supportedOmmKhr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPACITY_MICROMAP_FEATURES_KHR;
#endif
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
    VkPhysicalDeviceOpacityMicromapFeaturesEXT supportedOmmExt{};
    supportedOmmExt.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPACITY_MICROMAP_FEATURES_EXT;
#endif
#ifdef VK_EXT_COOPERATIVE_VECTOR_EXTENSION_NAME
    VkPhysicalDeviceCooperativeVectorFeaturesEXT supportedCoopVecExt{};
    supportedCoopVecExt.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_VECTOR_FEATURES_EXT;
#endif
#ifdef VK_NV_COOPERATIVE_VECTOR_EXTENSION_NAME
    VkPhysicalDeviceCooperativeVectorFeaturesNV supportedCoopVecNv{};
    supportedCoopVecNv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_VECTOR_FEATURES_NV;
#endif
#ifdef VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR supportedCoopMat{};
    supportedCoopMat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR;
#endif
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
    VkPhysicalDeviceDescriptorHeapFeaturesEXT supportedDescHeap{};
    supportedDescHeap.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT;
#endif

    supportedFeatures2.pNext = &supportedVk11;
    supportedVk11.pNext = &supportedVk12;
    supportedVk12.pNext = &supportedVk13;
    void** queryTail = &supportedVk13.pNext;
    auto chainQuery = [&](void* node, void** nextField) {
        *queryTail = node;
        queryTail = nextField;
    };
#ifdef VK_API_VERSION_1_4
    if (deviceApi14) {
        chainQuery(&supportedVk14, &supportedVk14.pNext);
    }
#endif
    if (hasAS) {
        chainQuery(&supportedAS, &supportedAS.pNext);
    }
    if (hasRQ) {
        chainQuery(&supportedRQ, &supportedRQ.pNext);
    }
#ifdef VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME
    if (hasRTPipelineExt) {
        chainQuery(&supportedRTPipeline, &supportedRTPipeline.pNext);
    }
#endif
#ifdef VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME
    if (hasRTMaint1Ext) {
        chainQuery(&supportedRTMaint1, &supportedRTMaint1.pNext);
    }
#endif
#ifdef VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME
    if (hasRTPosFetchExt) {
        chainQuery(&supportedRTPosFetch, &supportedRTPosFetch.pNext);
    }
#endif
#ifdef VK_EXT_RAY_TRACING_INVOCATION_REORDER_EXTENSION_NAME
    if (hasSERExt) {
        chainQuery(&supportedSER, &supportedSER.pNext);
    }
#endif
#ifdef VK_KHR_OPACITY_MICROMAP_EXTENSION_NAME
    if (hasOmmKhrExt) {
        chainQuery(&supportedOmmKhr, &supportedOmmKhr.pNext);
    }
#endif
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
    if (hasOmmExtExt && !hasOmmKhrExt) {
        chainQuery(&supportedOmmExt, &supportedOmmExt.pNext);
    }
#endif
#ifdef VK_EXT_COOPERATIVE_VECTOR_EXTENSION_NAME
    if (hasCoopVecExtExt) {
        chainQuery(&supportedCoopVecExt, &supportedCoopVecExt.pNext);
    }
#endif
#ifdef VK_NV_COOPERATIVE_VECTOR_EXTENSION_NAME
    if (hasCoopVecNvExt && !hasCoopVecExtExt) {
        chainQuery(&supportedCoopVecNv, &supportedCoopVecNv.pNext);
    }
#endif
#ifdef VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME
    if (hasCoopMatExt) {
        chainQuery(&supportedCoopMat, &supportedCoopMat.pNext);
    }
#endif
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
    if (hasDescHeapExt) {
        chainQuery(&supportedDescHeap, &supportedDescHeap.pNext);
    }
#endif

    m_physicalDevice.getFeatures2(&supportedFeatures2);

    // Probe RT Pipeline & HW SER properties before logical device creation so Ampere GPUs
    // reporting VK_RAY_TRACING_INVOCATION_REORDER_MODE_NONE_EXT are never misrouted as HW SER.
    bool hwSerReorderModeSupported = false;
    uint32_t rtShaderGroupHandleSize = 0u;
    uint32_t rtShaderGroupHandleAlignment = 0u;
    uint32_t rtShaderGroupBaseAlignment = 0u;
    {
        vk::PhysicalDeviceProperties2 probeProps2{};
        void** pTail = &probeProps2.pNext;
#ifdef VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME
        VkPhysicalDeviceRayTracingPipelinePropertiesKHR rtPipeProps{};
        rtPipeProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR;
        if (hasRTPipelineExt) {
            *pTail = &rtPipeProps;
            pTail = &rtPipeProps.pNext;
        }
#endif
#ifdef VK_EXT_RAY_TRACING_INVOCATION_REORDER_EXTENSION_NAME
        VkPhysicalDeviceRayTracingInvocationReorderPropertiesEXT serProps{};
        serProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_INVOCATION_REORDER_PROPERTIES_EXT;
        if (hasSERExt) {
            *pTail = &serProps;
            pTail = &serProps.pNext;
        }
#endif
        (void)pTail;
        m_physicalDevice.getProperties2(&probeProps2);
#ifdef VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME
        if (hasRTPipelineExt) {
            rtShaderGroupHandleSize = rtPipeProps.shaderGroupHandleSize;
            rtShaderGroupHandleAlignment = rtPipeProps.shaderGroupHandleAlignment;
            rtShaderGroupBaseAlignment = rtPipeProps.shaderGroupBaseAlignment;
        }
#endif
#ifdef VK_EXT_RAY_TRACING_INVOCATION_REORDER_EXTENSION_NAME
        if (hasSERExt) {
            hwSerReorderModeSupported = (serProps.rayTracingInvocationReorderReorderingHint ==
                                         VK_RAY_TRACING_INVOCATION_REORDER_MODE_REORDER_EXT) &&
                                        (supportedSER.rayTracingInvocationReorder == VK_TRUE);
        }
#endif
    }

    // Build enabled features chain
    vk::PhysicalDeviceFeatures2 enabledFeatures2{};
    vk::PhysicalDeviceVulkan11Features enabledVk11{};
    vk::PhysicalDeviceVulkan12Features enabledVk12{};
    vk::PhysicalDeviceVulkan13Features enabledVk13{};
#ifdef VK_API_VERSION_1_4
    VkPhysicalDeviceVulkan14Features enabledVk14{};
    enabledVk14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES;
#endif
    vk::PhysicalDeviceAccelerationStructureFeaturesKHR enabledAS{};
    vk::PhysicalDeviceRayQueryFeaturesKHR enabledRQ{};
#ifdef VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME
    VkPhysicalDeviceRayTracingPipelineFeaturesKHR enabledRTPipeline{};
    enabledRTPipeline.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
#endif
#ifdef VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME
    VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR enabledRTMaint1{};
    enabledRTMaint1.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR;
#endif
#ifdef VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME
    VkPhysicalDeviceRayTracingPositionFetchFeaturesKHR enabledRTPosFetch{};
    enabledRTPosFetch.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_POSITION_FETCH_FEATURES_KHR;
#endif
#ifdef VK_EXT_RAY_TRACING_INVOCATION_REORDER_EXTENSION_NAME
    VkPhysicalDeviceRayTracingInvocationReorderFeaturesEXT enabledSER{};
    enabledSER.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_INVOCATION_REORDER_FEATURES_EXT;
#endif

    // Vulkan 1.0 core features
    enabledFeatures2.features.fillModeNonSolid = supportedFeatures2.features.fillModeNonSolid;
    enabledFeatures2.features.geometryShader = supportedFeatures2.features.geometryShader;
    enabledFeatures2.features.samplerAnisotropy = supportedFeatures2.features.samplerAnisotropy;
    enabledFeatures2.features.shaderInt64 = supportedFeatures2.features.shaderInt64;
    enabledFeatures2.features.multiDrawIndirect = supportedFeatures2.features.multiDrawIndirect;
    enabledFeatures2.features.drawIndirectFirstInstance = supportedFeatures2.features.drawIndirectFirstInstance;
    m_supportsFillModeNonSolid = (enabledFeatures2.features.fillModeNonSolid == VK_TRUE);
    m_supportsMultiDrawIndirect = (enabledFeatures2.features.multiDrawIndirect == VK_TRUE);
    m_supportsDrawIndirectFirstInstance = (enabledFeatures2.features.drawIndirectFirstInstance == VK_TRUE);

    // Vulkan 1.1 core features (16-bit storage buffer access for compact FP16 GPU payloads)
    enabledVk11.storageBuffer16BitAccess = supportedVk11.storageBuffer16BitAccess;
    m_supportsStorageBuffer16BitAccess = (enabledVk11.storageBuffer16BitAccess == VK_TRUE);

    // Vulkan 1.2 core features (bindless descriptors, BDA, scalar block layout, timeline semaphores,
    // drawIndirectCount, shaderFloat16, Vulkan memory model)
    enabledVk12.bufferDeviceAddress = supportedVk12.bufferDeviceAddress;
    enabledVk12.descriptorIndexing = supportedVk12.descriptorIndexing;
    enabledVk12.shaderSampledImageArrayNonUniformIndexing = supportedVk12.shaderSampledImageArrayNonUniformIndexing;
    enabledVk12.shaderStorageBufferArrayNonUniformIndexing = supportedVk12.shaderStorageBufferArrayNonUniformIndexing;
    enabledVk12.shaderStorageImageArrayNonUniformIndexing = supportedVk12.shaderStorageImageArrayNonUniformIndexing;
    enabledVk12.descriptorBindingSampledImageUpdateAfterBind =
        supportedVk12.descriptorBindingSampledImageUpdateAfterBind;
    enabledVk12.descriptorBindingStorageBufferUpdateAfterBind =
        supportedVk12.descriptorBindingStorageBufferUpdateAfterBind;
    enabledVk12.descriptorBindingStorageImageUpdateAfterBind =
        supportedVk12.descriptorBindingStorageImageUpdateAfterBind;
    enabledVk12.descriptorBindingPartiallyBound = supportedVk12.descriptorBindingPartiallyBound;
    enabledVk12.descriptorBindingVariableDescriptorCount = supportedVk12.descriptorBindingVariableDescriptorCount;
    enabledVk12.runtimeDescriptorArray = supportedVk12.runtimeDescriptorArray;
    enabledVk12.scalarBlockLayout = supportedVk12.scalarBlockLayout;
    enabledVk12.timelineSemaphore = supportedVk12.timelineSemaphore;
    enabledVk12.drawIndirectCount = supportedVk12.drawIndirectCount;
    enabledVk12.shaderFloat16 = supportedVk12.shaderFloat16;
    enabledVk12.vulkanMemoryModel = supportedVk12.vulkanMemoryModel;
    enabledVk12.vulkanMemoryModelDeviceScope =
        (supportedVk12.vulkanMemoryModel == VK_TRUE) ? supportedVk12.vulkanMemoryModelDeviceScope : VK_FALSE;
    m_supportsBufferDeviceAddress = (enabledVk12.bufferDeviceAddress == VK_TRUE);
    m_supportsDrawIndirectCount = (enabledVk12.drawIndirectCount == VK_TRUE);
    m_supportsTimelineSemaphore = (enabledVk12.timelineSemaphore == VK_TRUE);
    m_supportsDescriptorIndexing = (enabledVk12.descriptorIndexing == VK_TRUE);
    m_supportsNonUniformSampledImageIndexing = (enabledVk12.shaderSampledImageArrayNonUniformIndexing == VK_TRUE);
    m_supportsDescriptorBindingPartiallyBound = (enabledVk12.descriptorBindingPartiallyBound == VK_TRUE);
    m_supportsDescriptorBindingSampledImageUpdateAfterBind =
        (enabledVk12.descriptorBindingSampledImageUpdateAfterBind == VK_TRUE);
    m_supportsRuntimeDescriptorArray = (enabledVk12.runtimeDescriptorArray == VK_TRUE);
    m_supportsShaderFloat16 = (enabledVk12.shaderFloat16 == VK_TRUE);
    m_supportsVulkanMemoryModel =
        (enabledVk12.vulkanMemoryModel == VK_TRUE) && (enabledVk12.vulkanMemoryModelDeviceScope == VK_TRUE);

    // Vulkan 1.3 core features (dynamic rendering, synchronization2, maintenance4, demote to helper)
    enabledVk13.dynamicRendering = supportedVk13.dynamicRendering;
    enabledVk13.synchronization2 = supportedVk13.synchronization2;
    enabledVk13.maintenance4 = supportedVk13.maintenance4;
    enabledVk13.shaderDemoteToHelperInvocation = supportedVk13.shaderDemoteToHelperInvocation;
    m_supportsDynamicRendering = (enabledVk13.dynamicRendering == VK_TRUE);

    enabledFeatures2.pNext = &enabledVk11;
    enabledVk11.pNext = &enabledVk12;
    enabledVk12.pNext = &enabledVk13;
    void** enableTail = &enabledVk13.pNext;
    auto chainEnable = [&](void* node, void** nextField) {
        *enableTail = node;
        enableTail = nextField;
    };

    m_supportsVulkan14 = false;
#ifdef VK_API_VERSION_1_4
    if (deviceApi14) {
        enabledVk14.maintenance5 = supportedVk14.maintenance5;
        enabledVk14.maintenance6 = supportedVk14.maintenance6;
        enabledVk14.pushDescriptor = supportedVk14.pushDescriptor;
        chainEnable(&enabledVk14, &enabledVk14.pNext);
        m_supportsVulkan14 = true;
    }
#endif

    // Device extensions
    std::vector<const char*> enabledExtensions(s_requiredDeviceExtensions.begin(), s_requiredDeviceExtensions.end());

    // Vulkan spec (VUID-VkDeviceCreateInfo-pProperties-04451): if VK_KHR_portability_subset
    // is exposed by the physical device (e.g., MoltenVK on macOS), it MUST be enabled.
    constexpr const char* kPortabilitySubsetExt = "VK_KHR_portability_subset";
    if (availExts.count(kPortabilitySubsetExt) > 0) {
        enabledExtensions.push_back(kPortabilitySubsetExt);
    }

    // Opportunistically enable hardware ray tracing (graceful non-RT fallback on CPU/non-RT GPUs).
    // Software CPU rasterizers (e.g. Mesa 25+ llvmpipe) may advertise experimental CPU ray_query /
    // acceleration_structure extensions that can crash or stall under Lumen GI; disable RT by
    // default on eCpu physical devices unless explicitly opted in via USD_VK_ALLOW_CPU_RT=1.
    const vk::PhysicalDeviceProperties physicalProps = m_physicalDevice.getProperties();
    const bool isCpuDevice = (physicalProps.deviceType == vk::PhysicalDeviceType::eCpu);
    const bool allowCpuRT = isEnvFlagEnabled("USD_VK_ALLOW_CPU_RT");
    const bool deviceSupportsRT = hasAS && hasDHO && hasRQ && (supportedVk12.bufferDeviceAddress == VK_TRUE) &&
                                  (supportedAS.accelerationStructure == VK_TRUE) && (supportedRQ.rayQuery == VK_TRUE);

    if (deviceSupportsRT && isCpuDevice && !allowCpuRT) {
        SPDLOG_INFO("VulkanContext: Skipping experimental ray tracing on CPU Vulkan device '{}' "
                    "(set USD_VK_ALLOW_CPU_RT=1 to override); using non-RT fallback path.",
                    physicalProps.deviceName.data());
    }

    const bool canEnableRT = deviceSupportsRT && (!isCpuDevice || allowCpuRT);

    m_supportsRayTracing = false;
    m_supportsRayTracingPipeline = false;
    m_supportsRayTracingMaintenance1 = false;
    m_supportsRayTracingPositionFetch = false;
    m_hasHardwareSER = false;
    m_supportsInvocationReorderExt = false;
    m_supportsOpacityMicromapKHR = false;
    m_supportsOpacityMicromapEXT = false;
    m_supportsCooperativeVectorEXT = false;
    m_supportsCooperativeVectorNV = false;
    m_supportsCooperativeMatrix = false;
    m_supportsDescriptorHeap = false;
    m_shaderGroupHandleSize = 0u;
    m_shaderGroupHandleAlignment = 0u;
    m_shaderGroupBaseAlignment = 0u;

    // Probed-only 2027-2028 capability flags (zero runtime use in #36)
#ifdef VK_KHR_OPACITY_MICROMAP_EXTENSION_NAME
    m_supportsOpacityMicromapKHR = hasOmmKhrExt && (supportedOmmKhr.micromap == VK_TRUE);
#endif
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
    m_supportsOpacityMicromapEXT =
        !m_supportsOpacityMicromapKHR && hasOmmExtExt && (supportedOmmExt.micromap == VK_TRUE);
#endif
#ifdef VK_EXT_COOPERATIVE_VECTOR_EXTENSION_NAME
    m_supportsCooperativeVectorEXT = hasCoopVecExtExt && (supportedCoopVecExt.cooperativeVector == VK_TRUE);
#endif
#ifdef VK_NV_COOPERATIVE_VECTOR_EXTENSION_NAME
    m_supportsCooperativeVectorNV =
        !m_supportsCooperativeVectorEXT && hasCoopVecNvExt && (supportedCoopVecNv.cooperativeVector == VK_TRUE);
#endif
#ifdef VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME
    m_supportsCooperativeMatrix = hasCoopMatExt && (supportedCoopMat.cooperativeMatrix == VK_TRUE);
#endif
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
    m_supportsDescriptorHeap = hasDescHeapExt && (supportedDescHeap.descriptorHeap == VK_TRUE);
#endif

    if (canEnableRT) {
        enabledExtensions.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
        enabledExtensions.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
        enabledExtensions.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);

        enabledAS.accelerationStructure = VK_TRUE;
        enabledAS.descriptorBindingAccelerationStructureUpdateAfterBind =
            supportedAS.descriptorBindingAccelerationStructureUpdateAfterBind;
        enabledRQ.rayQuery = VK_TRUE;

        chainEnable(&enabledAS, &enabledAS.pNext);
        chainEnable(&enabledRQ, &enabledRQ.pNext);
        m_supportsRayTracing = true;

#ifdef VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME
        if (hasRTMaint1Ext && supportedRTMaint1.rayTracingMaintenance1 == VK_TRUE) {
            enabledExtensions.push_back(VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME);
            enabledRTMaint1.rayTracingMaintenance1 = VK_TRUE;
            chainEnable(&enabledRTMaint1, &enabledRTMaint1.pNext);
            m_supportsRayTracingMaintenance1 = true;
        }
#endif
#ifdef VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME
        if (hasRTPosFetchExt && supportedRTPosFetch.rayTracingPositionFetch == VK_TRUE) {
            enabledExtensions.push_back(VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME);
            enabledRTPosFetch.rayTracingPositionFetch = VK_TRUE;
            chainEnable(&enabledRTPosFetch, &enabledRTPosFetch.pNext);
            m_supportsRayTracingPositionFetch = true;
        }
#endif
#ifdef VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME
        if (hasRTPipelineExt && supportedRTPipeline.rayTracingPipeline == VK_TRUE) {
            enabledExtensions.push_back(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);
            enabledRTPipeline.rayTracingPipeline = VK_TRUE;
            chainEnable(&enabledRTPipeline, &enabledRTPipeline.pNext);
            m_supportsRayTracingPipeline = true;
            m_shaderGroupHandleSize = rtShaderGroupHandleSize;
            m_shaderGroupHandleAlignment = rtShaderGroupHandleAlignment;
            m_shaderGroupBaseAlignment = rtShaderGroupBaseAlignment;
        }
#endif
#ifdef VK_EXT_RAY_TRACING_INVOCATION_REORDER_EXTENSION_NAME
        if (m_supportsRayTracingPipeline && hasSERExt && supportedSER.rayTracingInvocationReorder == VK_TRUE) {
            enabledExtensions.push_back(VK_EXT_RAY_TRACING_INVOCATION_REORDER_EXTENSION_NAME);
            enabledSER.rayTracingInvocationReorder = VK_TRUE;
            chainEnable(&enabledSER, &enabledSER.pNext);
            m_supportsInvocationReorderExt = true;
            // Strictly gate production HW SER auto-activation on REORDER_EXT (never NONE_EXT Ampere!)
            m_hasHardwareSER = hwSerReorderModeSupported;
        }
#endif
    }

    vk::DeviceCreateInfo createInfo{};
    createInfo.setPNext(&enabledFeatures2);
    createInfo.setQueueCreateInfoCount(static_cast<uint32_t>(queueCreateInfos.size()));
    createInfo.setPQueueCreateInfos(queueCreateInfos.data());
    createInfo.setPEnabledFeatures(nullptr); // Must be null when pNext contains PhysicalDeviceFeatures2
    createInfo.setEnabledExtensionCount(static_cast<uint32_t>(enabledExtensions.size()));
    createInfo.setPpEnabledExtensionNames(enabledExtensions.data());

    vk::Result result = m_physicalDevice.createDevice(&createInfo, nullptr, &m_device);
    if (result != vk::Result::eSuccess) {
        SPDLOG_ERROR("VulkanContext: vkCreateDevice failed: {}", vk::to_string(result));
        return false;
    }

    m_device.getQueue(graphicsFamily, 0, &m_graphicsQueue);
    m_device.getQueue(presentFamily, 0, &m_presentQueue);
    if (m_queueFamilyIndices.computeFamily.has_value()) {
        m_device.getQueue(m_queueFamilyIndices.computeFamily.value(), 0, &m_computeQueue);
        m_hasDedicatedComputeQueue = m_queueFamilyIndices.hasDedicatedCompute;
    } else {
        m_computeQueue = m_graphicsQueue;
        m_hasDedicatedComputeQueue = false;
    }

    // Query GPU timestamp period, bindless descriptor limits, and device-local VRAM heap size
    vk::PhysicalDeviceProperties2 props2{};
    vk::PhysicalDeviceVulkan12Properties vk12Props{};
    props2.pNext = &vk12Props;
    m_physicalDevice.getProperties2(&props2);
    const vk::PhysicalDeviceProperties& deviceProps = props2.properties;
    m_timestampPeriodNs = deviceProps.limits.timestampPeriod;
    if (deviceProps.limits.maxColorAttachments < 6u) {
        SPDLOG_ERROR(
            "VulkanContext: Selected device only supports {} color attachments (minimum 6 required for 6-MRT G-Buffer)",
            deviceProps.limits.maxColorAttachments);
        return false;
    }

    {
        uint32_t sampledLimit = std::min(
            {deviceProps.limits.maxPerStageDescriptorSampledImages, deviceProps.limits.maxPerStageDescriptorSamplers,
             deviceProps.limits.maxDescriptorSetSampledImages, deviceProps.limits.maxDescriptorSetSamplers});
        if (m_supportsDescriptorBindingSampledImageUpdateAfterBind) {
            const uint32_t uabLimit = std::min({vk12Props.maxPerStageDescriptorUpdateAfterBindSampledImages,
                                                vk12Props.maxPerStageDescriptorUpdateAfterBindSamplers,
                                                vk12Props.maxDescriptorSetUpdateAfterBindSampledImages,
                                                vk12Props.maxDescriptorSetUpdateAfterBindSamplers});
            if (uabLimit > 0u) {
                sampledLimit = std::max(sampledLimit, uabLimit);
            }
        }
        // Reserve 64 combined image sampler descriptors per stage for G-Buffer / Hi-Z / denoise inputs
        const uint32_t usableLimit = (sampledLimit > 64u) ? (sampledLimit - 64u) : sampledLimit;
        m_maxBindlessTextures = std::min(usableLimit, kMaxBindlessTextures);
        if (m_maxBindlessTextures == 0u) {
            m_maxBindlessTextures = 256u;
        }
    }

    {
        const vk::PhysicalDeviceMemoryProperties memProps = m_physicalDevice.getMemoryProperties();
        uint64_t largestLocalHeap = 0ull;
        for (uint32_t i = 0; i < memProps.memoryHeapCount; ++i) {
            if (memProps.memoryHeaps[i].flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
                largestLocalHeap = std::max<uint64_t>(largestLocalHeap, memProps.memoryHeaps[i].size);
            }
        }
        m_deviceLocalVramBytes = largestLocalHeap;
    }

    const std::vector<vk::QueueFamilyProperties> qfProps = m_physicalDevice.getQueueFamilyProperties();
    if (m_queueFamilyIndices.graphicsFamily.has_value() &&
        m_queueFamilyIndices.graphicsFamily.value() < qfProps.size()) {
        m_graphicsTimestampValidBits = qfProps[m_queueFamilyIndices.graphicsFamily.value()].timestampValidBits;
    }
    if (m_queueFamilyIndices.computeFamily.has_value() && m_queueFamilyIndices.computeFamily.value() < qfProps.size()) {
        m_computeTimestampValidBits = qfProps[m_queueFamilyIndices.computeFamily.value()].timestampValidBits;
    }

    SPDLOG_INFO("VulkanContext: Logical device ready (Vk14={}, RT={}, RTPipe={}, HwSER={}, RTMaint1={}, PosFetch={}, "
                "FP16={}, Sto16={}, MemModel={}, OMM={}/{}, CoopVec={}/{}, CoopMat={}, DescHeap={}, "
                "DynamicRendering={}, BDA={}, Wireframe={}, GeomShader={}, MaxColorAtts={}, "
                "AsyncCompute={} [family {}], MultiDrawIndirect={}, DrawIndirectCount={}, "
                "BindlessMax={}, PartiallyBound={}, UpdateAfterBind={}, RuntimeArray={}, VRAM={:.2f} GiB, "
                "TimestampPeriod={}ns)",
                m_supportsVulkan14 ? "ON" : "OFF", m_supportsRayTracing ? "ON" : "OFF",
                m_supportsRayTracingPipeline ? "ON" : "OFF", m_hasHardwareSER ? "ON" : "OFF",
                m_supportsRayTracingMaintenance1 ? "ON" : "OFF", m_supportsRayTracingPositionFetch ? "ON" : "OFF",
                m_supportsShaderFloat16 ? "ON" : "OFF", m_supportsStorageBuffer16BitAccess ? "ON" : "OFF",
                m_supportsVulkanMemoryModel ? "ON" : "OFF", m_supportsOpacityMicromapKHR ? "KHR" : "-",
                m_supportsOpacityMicromapEXT ? "EXT" : "-", m_supportsCooperativeVectorEXT ? "EXT" : "-",
                m_supportsCooperativeVectorNV ? "NV" : "-", m_supportsCooperativeMatrix ? "ON" : "OFF",
                m_supportsDescriptorHeap ? "ON" : "OFF", m_supportsDynamicRendering ? "ON" : "OFF",
                m_supportsBufferDeviceAddress ? "ON" : "OFF", m_supportsFillModeNonSolid ? "ON" : "OFF",
                (enabledFeatures2.features.geometryShader == VK_TRUE) ? "ON" : "OFF",
                deviceProps.limits.maxColorAttachments, m_hasDedicatedComputeQueue ? "DEDICATED" : "SHARED",
                getComputeQueueFamilyIndex(), m_supportsMultiDrawIndirect ? "ON" : "OFF",
                m_supportsDrawIndirectCount ? "ON" : "OFF", m_maxBindlessTextures,
                m_supportsDescriptorBindingPartiallyBound ? "ON" : "OFF",
                m_supportsDescriptorBindingSampledImageUpdateAfterBind ? "ON" : "OFF",
                m_supportsRuntimeDescriptorArray ? "ON" : "OFF",
                static_cast<double>(m_deviceLocalVramBytes) / (1024.0 * 1024.0 * 1024.0), m_timestampPeriodNs);
    return true;
}

bool VulkanContext::createCommandPool() {
    if (!m_queueFamilyIndices.graphicsFamily.has_value()) {
        SPDLOG_ERROR("VulkanContext::createCommandPool: Missing graphics queue family index");
        return false;
    }
    const uint32_t graphicsFamily = m_queueFamilyIndices.graphicsFamily.value();

    vk::CommandPoolCreateInfo poolInfo{};
    poolInfo.setQueueFamilyIndex(graphicsFamily);
    poolInfo.setFlags(vk::CommandPoolCreateFlagBits::eResetCommandBuffer);

    vk::Result result = m_device.createCommandPool(&poolInfo, nullptr, &m_commandPool);
    if (result != vk::Result::eSuccess) {
        SPDLOG_ERROR("VulkanContext: createCommandPool failed: {}", vk::to_string(result));
        return false;
    }

    // Dedicated transient pool for one-time upload/transfer commands so frame recording
    // on `m_commandPool` and single-time operations never contend on the same VkCommandPool.
    vk::CommandPoolCreateInfo singleTimePoolInfo{};
    singleTimePoolInfo.setQueueFamilyIndex(graphicsFamily);
    singleTimePoolInfo.setFlags(vk::CommandPoolCreateFlagBits::eTransient |
                                vk::CommandPoolCreateFlagBits::eResetCommandBuffer);

    result = m_device.createCommandPool(&singleTimePoolInfo, nullptr, &m_singleTimeCommandPool);
    if (result != vk::Result::eSuccess) {
        SPDLOG_ERROR("VulkanContext: createCommandPool (single-time) failed: {}", vk::to_string(result));
        m_device.destroyCommandPool(m_commandPool);
        m_commandPool = vk::CommandPool();
        return false;
    }
    return true;
}

bool VulkanContext::createVmaAllocator() {
    VmaVulkanFunctions vulkanFunctions{};
    vulkanFunctions.vkGetInstanceProcAddr = &vkGetInstanceProcAddr;
    vulkanFunctions.vkGetDeviceProcAddr = &vkGetDeviceProcAddr;

    VmaAllocatorCreateInfo allocatorInfo{};
    allocatorInfo.vulkanApiVersion = m_apiVersion;
    allocatorInfo.physicalDevice = static_cast<VkPhysicalDevice>(m_physicalDevice);
    allocatorInfo.device = static_cast<VkDevice>(m_device);
    allocatorInfo.instance = static_cast<VkInstance>(m_instance);
    allocatorInfo.pVulkanFunctions = &vulkanFunctions;
    if (m_supportsBufferDeviceAddress) {
        allocatorInfo.flags |= VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
    }

    VkResult res = vmaCreateAllocator(&allocatorInfo, &m_vmaAllocator);
    if (res != VK_SUCCESS) {
        SPDLOG_ERROR("VulkanContext: vmaCreateAllocator failed: {}", static_cast<int>(res));
        m_vmaAllocator = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

uint64_t VulkanContext::getVmaAllocatedBytes() const {
    if (m_vmaAllocator == VK_NULL_HANDLE) {
        return 0ull;
    }
    VmaTotalStatistics stats{};
    vmaCalculateStatistics(m_vmaAllocator, &stats);
    return stats.total.statistics.allocationBytes;
}

uint64_t VulkanContext::getVmaBlockBytes() const {
    if (m_vmaAllocator == VK_NULL_HANDLE) {
        return 0ull;
    }
    VmaTotalStatistics stats{};
    vmaCalculateStatistics(m_vmaAllocator, &stats);
    return stats.total.statistics.blockBytes;
}

uint32_t VulkanContext::getVmaAllocationCount() const {
    if (m_vmaAllocator == VK_NULL_HANDLE) {
        return 0u;
    }
    VmaTotalStatistics stats{};
    vmaCalculateStatistics(m_vmaAllocator, &stats);
    return stats.total.statistics.allocationCount;
}

uint32_t VulkanContext::findMemoryType(uint32_t typeFilter, vk::MemoryPropertyFlags properties) const {
    if (!m_physicalDevice) {
        return UINT32_MAX;
    }

    vk::PhysicalDeviceMemoryProperties memProperties = m_physicalDevice.getMemoryProperties();
    for (uint32_t i = 0; i < memProperties.memoryTypeCount; ++i) {
        if ((typeFilter & (1u << i)) && (memProperties.memoryTypes[i].propertyFlags & properties) == properties) {
            return i;
        }
    }
    return UINT32_MAX;
}

vk::Result VulkanContext::submitGraphicsQueue(uint32_t submitCount, const vk::SubmitInfo* submits,
                                              vk::Fence fence) const {
    if (!m_graphicsQueue || isDeviceLost()) {
        return vk::Result::eErrorDeviceLost;
    }
    std::unique_lock<std::mutex> queueLock;
    if (m_graphicsQueueMutex) {
        queueLock = std::unique_lock<std::mutex>(*m_graphicsQueueMutex);
    }
    const VkResult rawRes = vkQueueSubmit(static_cast<VkQueue>(m_graphicsQueue), submitCount,
                                          reinterpret_cast<const VkSubmitInfo*>(submits), static_cast<VkFence>(fence));
    if (rawRes == VK_SUCCESS && m_runtimeState) {
        m_runtimeState->graphicsSubmitCount.fetch_add(1u, std::memory_order_relaxed);
    }
    (void)checkDeviceLost(rawRes, "VulkanContext::submitGraphicsQueue");
    return static_cast<vk::Result>(rawRes);
}

bool VulkanContext::submitAndFreeSingleTimeCommandLocked(vk::CommandBuffer commandBuffer) const {
    if (!m_device || !m_singleTimeCommandPool || !commandBuffer) {
        return false;
    }
    if (isDeviceLost()) {
        m_device.freeCommandBuffers(m_singleTimeCommandPool, 1u, &commandBuffer);
        return false;
    }

    const VkResult endRes = vkEndCommandBuffer(static_cast<VkCommandBuffer>(commandBuffer));
    if (endRes != VK_SUCCESS) {
        (void)checkDeviceLost(endRes, "VulkanContext::endSingleTimeCommand");
        SPDLOG_ERROR("VulkanContext: vkEndCommandBuffer failed: {}", static_cast<int>(endRes));
        m_device.freeCommandBuffers(m_singleTimeCommandPool, 1u, &commandBuffer);
        return false;
    }

    vk::Fence fence;
    vk::FenceCreateInfo fenceInfo{};
    vk::Result res = m_device.createFence(&fenceInfo, nullptr, &fence);
    if (res != vk::Result::eSuccess) {
        (void)checkDeviceLost(res, "VulkanContext::createFence");
        SPDLOG_ERROR("VulkanContext: createFence failed: {}", vk::to_string(res));
        m_device.freeCommandBuffers(m_singleTimeCommandPool, 1u, &commandBuffer);
        return false;
    }

    vk::SubmitInfo submitInfo{};
    submitInfo.setCommandBufferCount(1u);
    submitInfo.setPCommandBuffers(&commandBuffer);

    if (m_runtimeState) {
        m_runtimeState->singleTimeSubmitCount.fetch_add(1u, std::memory_order_relaxed);
    }

    res = submitGraphicsQueue(1u, &submitInfo, fence);
    if (res != vk::Result::eSuccess) {
        SPDLOG_ERROR("VulkanContext: graphicsQueue.submit failed: {}", vk::to_string(res));
        m_device.destroyFence(fence);
        m_device.freeCommandBuffers(m_singleTimeCommandPool, 1u, &commandBuffer);
        return false;
    }

    res = waitForFenceBounded(fence, /*isSingleTime=*/true, "VulkanContext::singleTimeCommands");
    if (res == vk::Result::eTimeout) {
        // VUID-vkDestroyFence-fence-01120 / VUID-vkFreeCommandBuffers-pCommandBuffers-00047:
        // NEVER destroy a fence or free a command buffer whose GPU execution may still be in flight!
        SPDLOG_ERROR("VulkanContext: Single-time command fence timed out; leaving handle intact to satisfy VUID-01120");
        return false;
    }

    m_device.destroyFence(fence);
    m_device.freeCommandBuffers(m_singleTimeCommandPool, 1u, &commandBuffer);

    if (res != vk::Result::eSuccess) {
        SPDLOG_ERROR("VulkanContext: waitForFenceBounded failed: {}", vk::to_string(res));
        return false;
    }

    return true;
}

VulkanContext::SingleTimeCommandScope VulkanContext::acquireSingleTimeCommands() const {
    if (!m_device || !m_singleTimeCommandPool || !m_singleTimeCmdMutex || isDeviceLost()) {
        return {};
    }

    std::unique_lock<std::mutex> lock(*m_singleTimeCmdMutex);

    vk::CommandBufferAllocateInfo allocInfo{};
    allocInfo.setLevel(vk::CommandBufferLevel::ePrimary);
    allocInfo.setCommandPool(m_singleTimeCommandPool);
    allocInfo.setCommandBufferCount(1u);

    vk::CommandBuffer cmdBuffer;
    vk::Result res = m_device.allocateCommandBuffers(&allocInfo, &cmdBuffer);
    if (res != vk::Result::eSuccess) {
        (void)checkDeviceLost(res, "VulkanContext::allocateSingleTimeCommands");
        SPDLOG_ERROR("VulkanContext: allocateCommandBuffers failed: {}", vk::to_string(res));
        return {};
    }

    vk::CommandBufferBeginInfo beginInfo{};
    beginInfo.setFlags(vk::CommandBufferUsageFlagBits::eOneTimeSubmit);
    res = cmdBuffer.begin(&beginInfo);
    if (res != vk::Result::eSuccess) {
        (void)checkDeviceLost(res, "VulkanContext::beginSingleTimeCommands");
        SPDLOG_ERROR("VulkanContext: commandBuffer.begin failed: {}", vk::to_string(res));
        m_device.freeCommandBuffers(m_singleTimeCommandPool, 1u, &cmdBuffer);
        return {};
    }

    return SingleTimeCommandScope(this, std::move(lock), cmdBuffer);
}

vk::CommandBuffer VulkanContext::beginSingleTimeCommands() const {
    if (!m_device || !m_singleTimeCommandPool || !m_singleTimeCmdMutex || isDeviceLost()) {
        return vk::CommandBuffer();
    }

    // Hold m_singleTimeCmdMutex across allocation, caller recording, submit, and free
    // until endSingleTimeCommands() releases it (guarantees Vulkan external sync on the pool).
    m_singleTimeCmdMutex->lock();

    vk::CommandBufferAllocateInfo allocInfo{};
    allocInfo.setLevel(vk::CommandBufferLevel::ePrimary);
    allocInfo.setCommandPool(m_singleTimeCommandPool);
    allocInfo.setCommandBufferCount(1u);

    vk::CommandBuffer cmdBuffer;
    vk::Result res = m_device.allocateCommandBuffers(&allocInfo, &cmdBuffer);
    if (res != vk::Result::eSuccess) {
        (void)checkDeviceLost(res, "VulkanContext::beginSingleTimeCommands::allocate");
        m_singleTimeCmdMutex->unlock();
        SPDLOG_ERROR("VulkanContext: allocateCommandBuffers failed: {}", vk::to_string(res));
        return vk::CommandBuffer();
    }

    vk::CommandBufferBeginInfo beginInfo{};
    beginInfo.setFlags(vk::CommandBufferUsageFlagBits::eOneTimeSubmit);
    res = cmdBuffer.begin(&beginInfo);
    if (res != vk::Result::eSuccess) {
        (void)checkDeviceLost(res, "VulkanContext::beginSingleTimeCommands::begin");
        m_device.freeCommandBuffers(m_singleTimeCommandPool, 1u, &cmdBuffer);
        m_singleTimeCmdMutex->unlock();
        SPDLOG_ERROR("VulkanContext: commandBuffer.begin failed: {}", vk::to_string(res));
        return vk::CommandBuffer();
    }

    return cmdBuffer;
}

bool VulkanContext::endSingleTimeCommands(vk::CommandBuffer commandBuffer) const {
    if (!m_device || !m_singleTimeCommandPool || !commandBuffer) {
        return false;
    }

    struct MutexUnlockGuard {
        std::mutex* mtx = nullptr;
        ~MutexUnlockGuard() {
            if (mtx) {
                mtx->unlock();
            }
        }
    } unlockGuard{m_singleTimeCmdMutex.get()};

    return submitAndFreeSingleTimeCommandLocked(commandBuffer);
}

} // namespace usd_vk
