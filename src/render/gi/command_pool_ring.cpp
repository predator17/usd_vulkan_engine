#include "render/gi/command_pool_ring.hpp"
#include "render/vulkan_context.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>

namespace usd_vk {

// ============================================================================
// ThreadedCommandRecorder
// ============================================================================

ThreadedCommandRecorder::~ThreadedCommandRecorder() {
    stopWorkers();
    if (m_device) {
        destroyPools(m_device);
    }
}

void ThreadedCommandRecorder::stopWorkers() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stopping = true;
    }
    m_jobCv.notify_all();
    m_threads.clear(); // std::jthread joins cleanly on destruction
}

void ThreadedCommandRecorder::destroyPools(vk::Device device) {
    if (device) {
        for (auto& ring : m_frameRings) {
            for (auto& slot : ring.workers) {
                if (slot.pool) {
                    device.destroyCommandPool(slot.pool);
                    slot.pool = vk::CommandPool();
                    slot.secondaryCmd = vk::CommandBuffer();
                }
            }
            ring.workers.clear();
        }
    }
    m_frameRings.clear();
}

bool ThreadedCommandRecorder::initialize(VulkanContext& context, uint32_t framesInFlight, uint32_t workerCount) {
    if (m_initialized) {
        cleanup(context);
    }

    if (!context.isInitialized() || !context.getDevice()) {
        SPDLOG_ERROR("ThreadedCommandRecorder::initialize: VulkanContext is not initialized");
        return false;
    }

    m_device = context.getDevice();
    m_queueFamilyIndex = context.getGraphicsQueueFamilyIndex();
    m_framesInFlight = std::max(framesInFlight, 1u);

    if (workerCount == 0u) {
        const uint32_t hw = std::thread::hardware_concurrency();
        m_workerCount = std::clamp(hw == 0u ? 4u : hw, 2u, 8u);
    } else {
        m_workerCount = workerCount;
    }

    m_frameRings.resize(m_framesInFlight);
    for (uint32_t f = 0; f < m_framesInFlight; ++f) {
        m_frameRings[f].workers.resize(m_workerCount);
        for (uint32_t w = 0; w < m_workerCount; ++w) {
            vk::CommandPoolCreateInfo poolInfo{};
            poolInfo.setQueueFamilyIndex(m_queueFamilyIndex);
            poolInfo.setFlags(vk::CommandPoolCreateFlagBits::eTransient |
                              vk::CommandPoolCreateFlagBits::eResetCommandBuffer);

            vk::CommandPool pool;
            vk::Result res = m_device.createCommandPool(&poolInfo, nullptr, &pool);
            if (res != vk::Result::eSuccess) {
                SPDLOG_ERROR("ThreadedCommandRecorder: createCommandPool failed (frame={}, worker={}): {}", f, w,
                             vk::to_string(res));
                destroyPools(m_device);
                m_device = vk::Device();
                return false;
            }

            vk::CommandBufferAllocateInfo allocInfo{};
            allocInfo.setCommandPool(pool);
            allocInfo.setLevel(vk::CommandBufferLevel::eSecondary);
            allocInfo.setCommandBufferCount(1u);

            vk::CommandBuffer secCmd;
            res = m_device.allocateCommandBuffers(&allocInfo, &secCmd);
            if (res != vk::Result::eSuccess) {
                SPDLOG_ERROR("ThreadedCommandRecorder: allocateCommandBuffers failed (frame={}, worker={}): {}", f, w,
                             vk::to_string(res));
                m_device.destroyCommandPool(pool);
                destroyPools(m_device);
                m_device = vk::Device();
                return false;
            }

            m_frameRings[f].workers[w].pool = pool;
            m_frameRings[f].workers[w].secondaryCmd = secCmd;
        }
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stopping = false;
        m_jobGeneration = 0u;
        m_remainingTasks = 0u;
    }

    m_threads.reserve(m_workerCount);
    for (uint32_t w = 0; w < m_workerCount; ++w) {
        m_threads.emplace_back([this, w]() { workerLoop(w); });
    }

    m_initialized = true;
    SPDLOG_INFO("ThreadedCommandRecorder: Initialized ({} workers x {} frames-in-flight)", m_workerCount,
                m_framesInFlight);
    return true;
}

void ThreadedCommandRecorder::cleanup(VulkanContext& context) {
    if (!m_initialized && !m_device) {
        return;
    }

    stopWorkers();

    if (context.isInitialized() && context.getDevice()) {
        context.waitIdle();
    }

    vk::Device dev = context.getDevice() ? context.getDevice() : m_device;
    destroyPools(dev);

    m_device = vk::Device();
    m_queueFamilyIndex = UINT32_MAX;
    m_framesInFlight = 0u;
    m_workerCount = 0u;
    m_initialized = false;
}

void ThreadedCommandRecorder::workerLoop(uint32_t workerIndex) {
    uint64_t seenGeneration = 0u;

    while (true) {
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_jobCv.wait(lock, [&]() { return m_stopping || (m_jobGeneration > seenGeneration); });
            if (m_stopping) {
                return;
            }
            seenGeneration = m_jobGeneration;
        }

        if (workerIndex < m_currentJob.activeWorkers && m_currentJob.recordFn != nullptr) {
            const uint32_t activeWorkers = m_currentJob.activeWorkers;
            const uint32_t batchCount = m_currentJob.batchCount;
            const uint32_t base = batchCount / activeWorkers;
            const uint32_t rem = batchCount % activeWorkers;
            const uint32_t startBatch = workerIndex * base + std::min(workerIndex, rem);
            const uint32_t localCount = base + (workerIndex < rem ? 1u : 0u);

            WorkerPoolSlot& slot = m_frameRings[m_currentJob.frameSlot].workers[workerIndex];
            bool ok = false;

            try {
                const VkResult resetPoolRes =
                    vkResetCommandPool(static_cast<VkDevice>(m_device), static_cast<VkCommandPool>(slot.pool), 0u);
                if (resetPoolRes == VK_SUCCESS) {
                    vk::CommandBufferUsageFlags usage = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
                    if (m_currentJob.inheritanceInfo.renderPass || m_currentJob.inheritanceInfo.pNext != nullptr) {
                        usage |= vk::CommandBufferUsageFlagBits::eRenderPassContinue;
                    }

                    vk::CommandBufferBeginInfo beginInfo{};
                    beginInfo.setFlags(usage);
                    beginInfo.setPInheritanceInfo(&m_currentJob.inheritanceInfo);

                    if (slot.secondaryCmd.begin(&beginInfo) == vk::Result::eSuccess) {
                        for (uint32_t b = startBatch; b < startBatch + localCount; ++b) {
                            (*m_currentJob.recordFn)(slot.secondaryCmd, b, workerIndex);
                        }
                        const VkResult endRes = vkEndCommandBuffer(static_cast<VkCommandBuffer>(slot.secondaryCmd));
                        ok = (endRes == VK_SUCCESS);
                        if (!ok) {
                            SPDLOG_ERROR("ThreadedCommandRecorder: Worker {} vkEndCommandBuffer failed ({})",
                                         workerIndex, static_cast<int>(endRes));
                        }
                    }
                } else {
                    SPDLOG_ERROR("ThreadedCommandRecorder: Worker {} vkResetCommandPool failed ({})", workerIndex,
                                 static_cast<int>(resetPoolRes));
                }
            } catch (const std::exception& e) {
                SPDLOG_ERROR("ThreadedCommandRecorder: Worker {} threw exception: {}", workerIndex, e.what());
            } catch (...) {
                SPDLOG_ERROR("ThreadedCommandRecorder: Worker {} threw unknown exception", workerIndex);
            }

            m_currentJob.workerSucceeded[workerIndex] = ok ? 1u : 0u;
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_remainingTasks > 0u) {
                --m_remainingTasks;
            }
            if (m_remainingTasks == 0u) {
                m_doneCv.notify_one();
            }
        }
    }
}

std::vector<vk::CommandBuffer>
ThreadedCommandRecorder::recordParallel(uint32_t frameIdx, const vk::CommandBufferInheritanceInfo& inheritanceInfo,
                                        uint32_t batchCount, const RecordBatchFn& recordFn) {
    std::vector<vk::CommandBuffer> recorded;
    if (!m_initialized || batchCount == 0u || !recordFn || m_workerCount == 0u) {
        return recorded;
    }

    const uint32_t frameSlot = frameIdx % m_framesInFlight;
    const uint32_t activeWorkers = std::min(batchCount, m_workerCount);

    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_currentJob.frameSlot = frameSlot;
        m_currentJob.activeWorkers = activeWorkers;
        m_currentJob.batchCount = batchCount;
        m_currentJob.inheritanceInfo = inheritanceInfo;
        m_currentJob.recordFn = &recordFn;
        m_currentJob.workerSucceeded.assign(activeWorkers, 0u);
        m_remainingTasks = m_workerCount;
        ++m_jobGeneration;
    }

    m_jobCv.notify_all();

    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_doneCv.wait(lock, [&]() { return m_remainingTasks == 0u; });
    }

    recorded.reserve(activeWorkers);
    for (uint32_t w = 0; w < activeWorkers; ++w) {
        if (m_currentJob.workerSucceeded[w] != 0u) {
            recorded.push_back(m_frameRings[frameSlot].workers[w].secondaryCmd);
        }
    }
    return recorded;
}

// ============================================================================
// AsyncComputeSync
// ============================================================================

AsyncComputeSync::~AsyncComputeSync() {
    if (m_device) {
        destroyResources(m_device);
    }
}

void AsyncComputeSync::destroyResources(vk::Device device) {
    if (device) {
        if (m_computeCommandPool) {
            device.destroyCommandPool(m_computeCommandPool);
            m_computeCommandPool = vk::CommandPool();
        }
        if (m_timelineSemaphore) {
            device.destroySemaphore(m_timelineSemaphore);
            m_timelineSemaphore = vk::Semaphore();
        }
    }
    m_computeCommandBuffers.clear();
    m_slotSignaledValues.clear();
}

bool AsyncComputeSync::initialize(VulkanContext& context, uint32_t framesInFlight) {
    if (m_initialized) {
        cleanup(context);
    }

    if (!context.isInitialized() || !context.getDevice()) {
        SPDLOG_ERROR("AsyncComputeSync::initialize: VulkanContext is not initialized");
        return false;
    }

    if (!context.supportsTimelineSemaphore()) {
        SPDLOG_ERROR("AsyncComputeSync::initialize: Vulkan timelineSemaphore feature not supported");
        return false;
    }

    m_context = &context;
    m_device = context.getDevice();
    m_computeQueue = context.getComputeQueue();
    m_graphicsQueue = context.getGraphicsQueue();
    m_computeQueueFamily = context.getComputeQueueFamilyIndex();
    m_graphicsQueueFamily = context.getGraphicsQueueFamilyIndex();
    m_dedicatedCompute = context.hasDedicatedComputeQueue();
    m_framesInFlight = std::max(framesInFlight, 1u);
    m_currentValue = 0u;

    vk::SemaphoreTypeCreateInfo timelineInfo{};
    timelineInfo.setSemaphoreType(vk::SemaphoreType::eTimeline);
    timelineInfo.setInitialValue(0ull);

    vk::SemaphoreCreateInfo semInfo{};
    semInfo.setPNext(&timelineInfo);
    vk::Result res = m_device.createSemaphore(&semInfo, nullptr, &m_timelineSemaphore);
    if (res != vk::Result::eSuccess) {
        SPDLOG_ERROR("AsyncComputeSync: Failed to create timeline semaphore: {}", vk::to_string(res));
        m_device = vk::Device();
        return false;
    }

    vk::CommandPoolCreateInfo poolInfo{};
    poolInfo.setQueueFamilyIndex(m_computeQueueFamily);
    poolInfo.setFlags(vk::CommandPoolCreateFlagBits::eResetCommandBuffer);
    res = m_device.createCommandPool(&poolInfo, nullptr, &m_computeCommandPool);
    if (res != vk::Result::eSuccess) {
        SPDLOG_ERROR("AsyncComputeSync: Failed to create compute command pool: {}", vk::to_string(res));
        destroyResources(m_device);
        m_device = vk::Device();
        return false;
    }

    m_computeCommandBuffers.resize(m_framesInFlight);
    m_slotSignaledValues.assign(m_framesInFlight, 0ull);

    vk::CommandBufferAllocateInfo allocInfo{};
    allocInfo.setCommandPool(m_computeCommandPool);
    allocInfo.setLevel(vk::CommandBufferLevel::ePrimary);
    allocInfo.setCommandBufferCount(m_framesInFlight);
    res = m_device.allocateCommandBuffers(&allocInfo, m_computeCommandBuffers.data());
    if (res != vk::Result::eSuccess) {
        SPDLOG_ERROR("AsyncComputeSync: Failed to allocate compute command buffers: {}", vk::to_string(res));
        destroyResources(m_device);
        m_device = vk::Device();
        return false;
    }

    m_initialized = true;
    SPDLOG_INFO("AsyncComputeSync: Initialized ({} queue family {}, {} frames-in-flight, timeline semaphore active)",
                m_dedicatedCompute ? "DEDICATED async compute" : "SHARED graphics/compute", m_computeQueueFamily,
                m_framesInFlight);
    return true;
}

void AsyncComputeSync::cleanup(VulkanContext& context) {
    if (!m_initialized && !m_device) {
        return;
    }

    if (context.isInitialized() && context.getDevice()) {
        context.waitIdle();
    }

    vk::Device dev = context.getDevice() ? context.getDevice() : m_device;
    destroyResources(dev);

    m_context = nullptr;
    m_device = vk::Device();
    m_computeQueue = vk::Queue();
    m_graphicsQueue = vk::Queue();
    m_framesInFlight = 0u;
    m_computeQueueFamily = UINT32_MAX;
    m_graphicsQueueFamily = UINT32_MAX;
    m_currentValue = 0u;
    m_dedicatedCompute = false;
    m_initialized = false;
}

vk::CommandBuffer AsyncComputeSync::beginComputeCommands(uint32_t frameIdx) {
    if (!m_initialized || m_computeCommandBuffers.empty() || (m_context && m_context->isDeviceLost())) {
        return vk::CommandBuffer();
    }

    const uint32_t slot = frameIdx % m_framesInFlight;
    if (m_slotSignaledValues[slot] > 0ull) {
        if (!waitHost(m_slotSignaledValues[slot])) {
            SPDLOG_ERROR("AsyncComputeSync: Timed out or lost waiting for previous compute slot {}", slot);
            return vk::CommandBuffer();
        }
    }

    vk::CommandBuffer cmd = m_computeCommandBuffers[slot];
    const VkResult resetRes = vkResetCommandBuffer(static_cast<VkCommandBuffer>(cmd), 0u);
    if (resetRes != VK_SUCCESS) {
        if (m_context) {
            (void)m_context->checkDeviceLost(resetRes, "AsyncComputeSync::resetComputeCommandBuffer");
        }
        SPDLOG_ERROR("AsyncComputeSync: vkResetCommandBuffer failed for slot {}: {}", slot, static_cast<int>(resetRes));
        return vk::CommandBuffer();
    }

    vk::CommandBufferBeginInfo beginInfo{};
    beginInfo.setFlags(vk::CommandBufferUsageFlagBits::eOneTimeSubmit);
    vk::Result beginRes = cmd.begin(&beginInfo);
    if (beginRes != vk::Result::eSuccess) {
        if (m_context) {
            (void)m_context->checkDeviceLost(beginRes, "AsyncComputeSync::beginComputeCommands");
        }
        SPDLOG_ERROR("AsyncComputeSync: Failed to begin compute command buffer for slot {}", slot);
        return vk::CommandBuffer();
    }
    return cmd;
}

uint64_t AsyncComputeSync::submitCompute(uint32_t frameIdx, uint64_t waitValue, vk::PipelineStageFlags waitStage) {
    if (!m_initialized || m_computeCommandBuffers.empty() || (m_context && m_context->isDeviceLost())) {
        return 0ull;
    }

    const uint32_t slot = frameIdx % m_framesInFlight;
    vk::CommandBuffer cmd = m_computeCommandBuffers[slot];

    const VkResult endRes = vkEndCommandBuffer(static_cast<VkCommandBuffer>(cmd));
    if (endRes != VK_SUCCESS) {
        if (m_context) {
            (void)m_context->checkDeviceLost(endRes, "AsyncComputeSync::endComputeCommandBuffer");
        }
        SPDLOG_ERROR("AsyncComputeSync::submitCompute: vkEndCommandBuffer failed: {}", static_cast<int>(endRes));
        return 0ull;
    }

    const uint64_t signalValue = ++m_currentValue;

    vk::TimelineSemaphoreSubmitInfo timelineInfo{};
    timelineInfo.setSignalSemaphoreValueCount(1u);
    timelineInfo.setPSignalSemaphoreValues(&signalValue);

    vk::SubmitInfo submitInfo{};
    submitInfo.setPNext(&timelineInfo);
    submitInfo.setCommandBufferCount(1u);
    submitInfo.setPCommandBuffers(&cmd);
    submitInfo.setSignalSemaphoreCount(1u);
    submitInfo.setPSignalSemaphores(&m_timelineSemaphore);

    if (waitValue > 0ull) {
        timelineInfo.setWaitSemaphoreValueCount(1u);
        timelineInfo.setPWaitSemaphoreValues(&waitValue);
        submitInfo.setWaitSemaphoreCount(1u);
        submitInfo.setPWaitSemaphores(&m_timelineSemaphore);
        submitInfo.setPWaitDstStageMask(&waitStage);
    }

    vk::Result submitRes = vk::Result::eErrorDeviceLost;
    if (!m_dedicatedCompute && m_context != nullptr) {
        // Shared graphics/compute queue: route through VulkanContext's externally synchronized mutex
        submitRes = m_context->submitGraphicsQueue(1u, &submitInfo, vk::Fence());
    } else {
        const VkResult rawRes = vkQueueSubmit(static_cast<VkQueue>(m_computeQueue), 1u,
                                              reinterpret_cast<const VkSubmitInfo*>(&submitInfo), VK_NULL_HANDLE);
        if (rawRes != VK_SUCCESS && m_context) {
            (void)m_context->checkDeviceLost(rawRes, "AsyncComputeSync::submitCompute");
        }
        submitRes = static_cast<vk::Result>(rawRes);
    }
    if (submitRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("AsyncComputeSync::submitCompute: queue submit failed: {}", vk::to_string(submitRes));
        return 0ull;
    }

    m_slotSignaledValues[slot] = signalValue;
    return signalValue;
}

bool AsyncComputeSync::submitGraphicsWaitCompute(vk::CommandBuffer graphicsCmd, uint64_t waitComputeValue,
                                                 vk::PipelineStageFlags waitStage, uint64_t* outGraphicsSignalValue,
                                                 vk::Fence fence) {
    if (!m_initialized || !graphicsCmd || !m_graphicsQueue || (m_context && m_context->isDeviceLost())) {
        return false;
    }

    uint64_t graphicsSignalValue = 0ull;

    vk::TimelineSemaphoreSubmitInfo timelineInfo{};
    vk::SubmitInfo submitInfo{};
    submitInfo.setPNext(&timelineInfo);
    submitInfo.setCommandBufferCount(1u);
    submitInfo.setPCommandBuffers(&graphicsCmd);

    if (waitComputeValue > 0ull) {
        timelineInfo.setWaitSemaphoreValueCount(1u);
        timelineInfo.setPWaitSemaphoreValues(&waitComputeValue);
        submitInfo.setWaitSemaphoreCount(1u);
        submitInfo.setPWaitSemaphores(&m_timelineSemaphore);
        submitInfo.setPWaitDstStageMask(&waitStage);
    }

    if (outGraphicsSignalValue != nullptr) {
        graphicsSignalValue = ++m_currentValue;
        timelineInfo.setSignalSemaphoreValueCount(1u);
        timelineInfo.setPSignalSemaphoreValues(&graphicsSignalValue);
        submitInfo.setSignalSemaphoreCount(1u);
        submitInfo.setPSignalSemaphores(&m_timelineSemaphore);
    }

    vk::Result res = vk::Result::eErrorDeviceLost;
    if (m_context) {
        res = m_context->submitGraphicsQueue(1u, &submitInfo, fence);
    } else {
        const VkResult rawRes = vkQueueSubmit(static_cast<VkQueue>(m_graphicsQueue), 1u,
                                              reinterpret_cast<const VkSubmitInfo*>(&submitInfo),
                                              static_cast<VkFence>(fence));
        res = static_cast<vk::Result>(rawRes);
    }
    if (res != vk::Result::eSuccess) {
        SPDLOG_ERROR("AsyncComputeSync::submitGraphicsWaitCompute: graphicsQueue.submit failed: {}",
                     vk::to_string(res));
        return false;
    }

    if (outGraphicsSignalValue != nullptr) {
        *outGraphicsSignalValue = graphicsSignalValue;
    }
    return true;
}

bool AsyncComputeSync::waitHost(uint64_t value, uint64_t timeoutNs) const {
    if (!m_initialized || !m_device || !m_timelineSemaphore || (m_context && m_context->isDeviceLost())) {
        return false;
    }

    if (timeoutNs == UINT64_MAX && m_context != nullptr) {
        return m_context->waitForTimelineSemaphoreBounded(m_timelineSemaphore, value, "AsyncComputeSync::waitHost") ==
               vk::Result::eSuccess;
    }

    VkSemaphore rawSem = static_cast<VkSemaphore>(m_timelineSemaphore);
    VkSemaphoreWaitInfo waitInfo{};
    waitInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
    waitInfo.semaphoreCount = 1u;
    waitInfo.pSemaphores = &rawSem;
    waitInfo.pValues = &value;

    VkResult res = vkWaitSemaphores(static_cast<VkDevice>(m_device), &waitInfo, timeoutNs);
    if (res != VK_SUCCESS && m_context) {
        (void)m_context->checkDeviceLost(res, "AsyncComputeSync::waitHost");
    }
    return res == VK_SUCCESS;
}

bool AsyncComputeSync::signalHost(uint64_t value) {
    if (!m_initialized || !m_device || !m_timelineSemaphore || (m_context && m_context->isDeviceLost())) {
        return false;
    }

    VkSemaphoreSignalInfo signalInfo{};
    signalInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
    signalInfo.semaphore = static_cast<VkSemaphore>(m_timelineSemaphore);
    signalInfo.value = value;

    VkResult res = vkSignalSemaphore(static_cast<VkDevice>(m_device), &signalInfo);
    if (res != VK_SUCCESS && m_context) {
        (void)m_context->checkDeviceLost(res, "AsyncComputeSync::signalHost");
    }
    if (res == VK_SUCCESS && value > m_currentValue) {
        m_currentValue = value;
    }
    return res == VK_SUCCESS;
}

uint64_t AsyncComputeSync::getCompletedTimelineValue() const {
    if (!m_initialized || !m_device || !m_timelineSemaphore || (m_context && m_context->isDeviceLost())) {
        return 0ull;
    }

    uint64_t value = 0ull;
    VkResult res = vkGetSemaphoreCounterValue(static_cast<VkDevice>(m_device),
                                              static_cast<VkSemaphore>(m_timelineSemaphore), &value);
    if (res != VK_SUCCESS && m_context) {
        (void)m_context->checkDeviceLost(res, "AsyncComputeSync::getCompletedTimelineValue");
    }
    return (res == VK_SUCCESS) ? value : 0ull;
}

} // namespace usd_vk
