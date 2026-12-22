#pragma once

#include <vulkan/vulkan.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace usd_vk {

class VulkanContext;

/**
 * @brief Multi-threaded secondary command buffer pool ring backed by `std::jthread` workers.
 *
 * Owns one `vk::CommandPool` + secondary `vk::CommandBuffer` (`eSecondary`) per worker per
 * frame-in-flight so each worker thread resets and records into its own isolated Vulkan pool
 * with zero cross-thread pool contention and zero validation errors.
 */
class ThreadedCommandRecorder {
public:
    using RecordBatchFn = std::function<void(vk::CommandBuffer cmd, uint32_t batchIndex, uint32_t workerIndex)>;

    ThreadedCommandRecorder() = default;
    ~ThreadedCommandRecorder();

    ThreadedCommandRecorder(const ThreadedCommandRecorder&) = delete;
    ThreadedCommandRecorder& operator=(const ThreadedCommandRecorder&) = delete;
    ThreadedCommandRecorder(ThreadedCommandRecorder&&) = delete;
    ThreadedCommandRecorder& operator=(ThreadedCommandRecorder&&) = delete;

    /**
     * @brief Initialize per-frame, per-worker command pools and spawn persistent `std::jthread` pool.
     *
     * Passing `workerCount == 0` chooses `std::clamp(hardware_concurrency, 2u, 8u)`.
     */
    bool initialize(VulkanContext& context,
                    uint32_t framesInFlight = 2u,
                    uint32_t workerCount = 0u);

    void cleanup(VulkanContext& context);

    bool     isInitialized() const { return m_initialized; }
    uint32_t getWorkerCount() const { return m_workerCount; }
    uint32_t getFramesInFlight() const { return m_framesInFlight; }

    /**
     * @brief Partition `batchCount` work items across worker threads, record secondary command
     *        buffers in parallel, and return the recorded buffers in deterministic batch order
     *        ready for `primaryCmd.executeCommands(...)`.
     */
    std::vector<vk::CommandBuffer> recordParallel(
        uint32_t frameIdx,
        const vk::CommandBufferInheritanceInfo& inheritanceInfo,
        uint32_t batchCount,
        const RecordBatchFn& recordFn);

private:
    struct WorkerPoolSlot {
        vk::CommandPool   pool;
        vk::CommandBuffer secondaryCmd;
    };

    struct FrameRing {
        std::vector<WorkerPoolSlot> workers;
    };

    struct DispatchJob {
        uint32_t                         frameSlot       = 0u;
        uint32_t                         activeWorkers   = 0u;
        uint32_t                         batchCount      = 0u;
        vk::CommandBufferInheritanceInfo inheritanceInfo{};
        const RecordBatchFn*             recordFn        = nullptr;
        std::vector<uint8_t>             workerSucceeded;
    };

    void workerLoop(uint32_t workerIndex);
    void stopWorkers();
    void destroyPools(vk::Device device);

    vk::Device             m_device;
    uint32_t               m_queueFamilyIndex = UINT32_MAX;
    uint32_t               m_framesInFlight   = 0u;
    uint32_t               m_workerCount      = 0u;
    std::vector<FrameRing> m_frameRings;

    std::vector<std::jthread> m_threads;
    std::mutex                m_mutex;
    std::condition_variable   m_jobCv;
    std::condition_variable   m_doneCv;
    DispatchJob               m_currentJob{};
    uint64_t                  m_jobGeneration  = 0u;
    uint32_t                  m_remainingTasks = 0u;
    bool                      m_stopping       = false;
    bool                      m_initialized    = false;
};

/**
 * @brief Vulkan 1.2/1.3 Timeline Semaphore + Async Compute command ring synchronizer.
 *
 * Submits compute command buffers to `VulkanContext::getComputeQueue()` (dedicated async
 * compute family on RTX GPUs, or clean graphics-queue fallback when unavailable) using a
 * monotonic `vk::SemaphoreType::eTimeline` semaphore for zero-stall overlap with graphics.
 */
class AsyncComputeSync {
public:
    AsyncComputeSync() = default;
    ~AsyncComputeSync();

    AsyncComputeSync(const AsyncComputeSync&) = delete;
    AsyncComputeSync& operator=(const AsyncComputeSync&) = delete;
    AsyncComputeSync(AsyncComputeSync&&) = delete;
    AsyncComputeSync& operator=(AsyncComputeSync&&) = delete;

    bool initialize(VulkanContext& context, uint32_t framesInFlight = 2u);
    void cleanup(VulkanContext& context);

    bool     isInitialized() const { return m_initialized; }
    bool     isUsingDedicatedComputeQueue() const { return m_dedicatedCompute; }
    bool     needsQueueFamilyTransfer() const {
        return m_dedicatedCompute && (m_computeQueueFamily != m_graphicsQueueFamily);
    }
    uint32_t getComputeQueueFamilyIndex() const { return m_computeQueueFamily; }
    uint32_t getGraphicsQueueFamilyIndex() const { return m_graphicsQueueFamily; }
    vk::Semaphore getTimelineSemaphore() const { return m_timelineSemaphore; }

    /**
     * @brief Wait for any previous submission on `frameIdx`'s slot, reset, and begin recording
     *        an async compute primary command buffer.
     */
    vk::CommandBuffer beginComputeCommands(uint32_t frameIdx);

    /**
     * @brief End and submit `frameIdx`'s compute command buffer to the compute queue, optionally
     *        waiting on `waitValue`, and signaling a new monotonic timeline value returned to caller.
     *
     * Returns `0` on error.
     */
    uint64_t submitCompute(uint32_t frameIdx,
                           uint64_t waitValue = 0u,
                           vk::PipelineStageFlags waitStage = vk::PipelineStageFlagBits::eComputeShader);

    /**
     * @brief Submit a recorded graphics command buffer that waits on `waitComputeValue` from the
     *        timeline semaphore (and optionally signals a new timeline value and/or fence).
     */
    bool submitGraphicsWaitCompute(
        vk::CommandBuffer graphicsCmd,
        uint64_t waitComputeValue,
        vk::PipelineStageFlags waitStage =
            vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader,
        uint64_t* outGraphicsSignalValue = nullptr,
        vk::Fence fence = vk::Fence());

    /**
     * @brief Block the host until the timeline semaphore reaches `value`.
     */
    bool waitHost(uint64_t value, uint64_t timeoutNs = UINT64_MAX) const;

    /**
     * @brief Signal the timeline semaphore from the host to `value`.
     */
    bool signalHost(uint64_t value);

    uint64_t getCurrentTimelineValue() const { return m_currentValue; }
    uint64_t getCompletedTimelineValue() const;
    uint64_t allocateNextTimelineValue() { return ++m_currentValue; }

private:
    void destroyResources(vk::Device device);

    vk::Device                     m_device;
    vk::Queue                      m_computeQueue;
    vk::Queue                      m_graphicsQueue;
    vk::CommandPool                m_computeCommandPool;
    std::vector<vk::CommandBuffer> m_computeCommandBuffers;
    std::vector<uint64_t>          m_slotSignaledValues;
    vk::Semaphore                  m_timelineSemaphore;

    uint32_t m_framesInFlight      = 0u;
    uint32_t m_computeQueueFamily  = UINT32_MAX;
    uint32_t m_graphicsQueueFamily = UINT32_MAX;
    uint64_t m_currentValue        = 0u;
    bool     m_dedicatedCompute    = false;
    bool     m_initialized         = false;
};

} // namespace usd_vk
