#pragma once

#include <vulkan/vulkan.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace usd_vk {

class VulkanContext;

struct GpuPassTiming {
    std::string name;
    double      durationMs = 0.0;
    uint32_t    depth      = 0u;
};

/**
 * @brief Ring-buffered Vulkan GPU timestamp profiler (`vk::QueryPool`, `eTimestamp`).
 *
 * Allocates one timestamp query pool per frame-in-flight so queries can be reset cleanly
 * at the start of each frame (`beginFrame`, outside any render pass) and collected without
 * race conditions after the corresponding frame completes. Degrades safely to a zero-cost
 * no-op when the physical device reports `timestampValidBits == 0`.
 */
class GpuProfiler {
public:
    GpuProfiler() = default;
    ~GpuProfiler();

    GpuProfiler(const GpuProfiler&) = delete;
    GpuProfiler& operator=(const GpuProfiler&) = delete;
    GpuProfiler(GpuProfiler&&) = delete;
    GpuProfiler& operator=(GpuProfiler&&) = delete;

    bool initialize(VulkanContext& context,
                    uint32_t framesInFlight = 2u,
                    uint32_t maxTimestampsPerFrame = 64u,
                    bool useComputeQueue = false);

    void cleanup(VulkanContext& context);

    bool isInitialized() const { return m_initialized; }
    bool isSupported() const { return m_supported; }
    uint32_t getFramesInFlight() const { return m_framesInFlight; }
    uint32_t getMaxTimestampsPerFrame() const { return m_maxTimestampsPerFrame; }
    float getTimestampPeriodNs() const { return m_timestampPeriodNs; }

    /**
     * @brief Reset the query pool for `frameIdx` (must be called outside a render pass).
     */
    void beginFrame(vk::CommandBuffer cmd, uint32_t frameIdx);

    /**
     * @brief Require explicit `markFrameSubmitted(frameIdx)` before `collectResults(..., waitForResults=true)`
     *        issues `VK_QUERY_RESULT_WAIT_BIT` (prevents indefinite hangs after aborted submissions).
     */
    void setRequireExplicitSubmit(bool required) { m_requireExplicitSubmit = required; }

    /**
     * @brief Mark `frameIdx` as successfully submitted to the GPU queue.
     */
    void markFrameSubmitted(uint32_t frameIdx);

    /**
     * @brief Cancel an unsubmitted/aborted frame slot so queries are never waited on.
     */
    void cancelFrame(uint32_t frameIdx);

    /**
     * @brief Record a GPU start timestamp for a named pass scope.
     */
    void beginScope(vk::CommandBuffer cmd, uint32_t frameIdx, std::string_view name);

    /**
     * @brief Record a GPU end timestamp for the matching named pass scope.
     */
    void endScope(vk::CommandBuffer cmd, uint32_t frameIdx, std::string_view name);

    /**
     * @brief Read back completed GPU timestamp deltas for `frameIdx`.
     *
     * Returns per-pass timings (`name`, `durationMs`, `depth`) and updates `getTotalGpuMs()`.
     * When `outTotalGpuMs` is non-null, writes the frame's total GPU elapsed time in ms.
     */
    std::vector<GpuPassTiming> collectResults(vk::Device device,
                                              uint32_t frameIdx,
                                              double* outTotalGpuMs = nullptr,
                                              bool waitForResults = true);

    double getTotalGpuMs() const { return m_totalGpuMs; }
    const std::vector<GpuPassTiming>& getLastResults() const { return m_lastResults; }

private:
    struct RecordedScope {
        std::string name;
        uint32_t    startQuery = UINT32_MAX;
        uint32_t    endQuery   = UINT32_MAX;
        uint32_t    depth      = 0u;
    };

    struct FrameSlot {
        vk::QueryPool              queryPool;
        std::vector<RecordedScope> scopes;
        std::vector<uint32_t>      openStack;
        uint32_t                   nextQuery  = 0u;
        bool                       frameBegun = false;
        bool                       submitted  = false;
    };

    void destroyPools(vk::Device device);
    double ticksToMs(uint64_t startTick, uint64_t endTick) const;

    vk::Device             m_device;
    std::vector<FrameSlot> m_slots;
    uint32_t               m_framesInFlight      = 0u;
    uint32_t               m_maxTimestampsPerFrame = 0u;
    float                  m_timestampPeriodNs   = 0.0f;
    uint32_t               m_timestampValidBits  = 0u;
    bool                   m_initialized         = false;
    bool                   m_supported           = false;
    bool                   m_requireExplicitSubmit = false;

    double                     m_totalGpuMs = 0.0;
    std::vector<GpuPassTiming> m_lastResults;
};

/**
 * @brief RAII helper that pairs `GpuProfiler::beginScope` and `GpuProfiler::endScope`.
 */
class ScopedGpuProfile {
public:
    ScopedGpuProfile(GpuProfiler& profiler,
                     vk::CommandBuffer cmd,
                     uint32_t frameIdx,
                     std::string_view name)
        : m_profiler(&profiler)
        , m_cmd(cmd)
        , m_frameIdx(frameIdx)
        , m_name(name)
    {
        m_profiler->beginScope(m_cmd, m_frameIdx, m_name);
    }

    ~ScopedGpuProfile() {
        if (m_profiler) {
            m_profiler->endScope(m_cmd, m_frameIdx, m_name);
        }
    }

    ScopedGpuProfile(const ScopedGpuProfile&) = delete;
    ScopedGpuProfile& operator=(const ScopedGpuProfile&) = delete;

private:
    GpuProfiler*      m_profiler = nullptr;
    vk::CommandBuffer m_cmd;
    uint32_t          m_frameIdx = 0u;
    std::string       m_name;
};

} // namespace usd_vk
