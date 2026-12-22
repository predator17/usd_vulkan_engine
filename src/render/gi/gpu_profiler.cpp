#include "render/gi/gpu_profiler.hpp"
#include "render/vulkan_context.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <limits>

namespace usd_vk {

GpuProfiler::~GpuProfiler() {
    if (m_device) {
        destroyPools(m_device);
    }
}

void GpuProfiler::destroyPools(vk::Device device) {
    if (device) {
        for (auto& slot : m_slots) {
            if (slot.queryPool) {
                device.destroyQueryPool(slot.queryPool);
                slot.queryPool = vk::QueryPool();
            }
            slot.scopes.clear();
            slot.openStack.clear();
            slot.nextQuery  = 0u;
            slot.frameBegun = false;
            slot.submitted  = false;
        }
    }
    m_slots.clear();
}

bool GpuProfiler::initialize(VulkanContext& context,
                             uint32_t framesInFlight,
                             uint32_t maxTimestampsPerFrame,
                             bool useComputeQueue) {
    if (m_initialized) {
        cleanup(context);
    }

    if (!context.isInitialized() || !context.getDevice()) {
        SPDLOG_ERROR("GpuProfiler::initialize: VulkanContext is not initialized");
        return false;
    }

    m_device                = context.getDevice();
    m_framesInFlight        = std::max(framesInFlight, 1u);
    m_maxTimestampsPerFrame = std::max(maxTimestampsPerFrame, 2u);
    m_timestampPeriodNs     = context.getTimestampPeriodNs();
    m_timestampValidBits    = useComputeQueue
                                  ? context.getComputeTimestampValidBits()
                                  : context.getGraphicsTimestampValidBits();
    m_totalGpuMs            = 0.0;
    m_lastResults.clear();

    m_supported = (m_timestampValidBits > 0u) && (m_timestampPeriodNs > 0.0f);
    if (!m_supported) {
        SPDLOG_INFO("GpuProfiler: GPU timestamps unavailable on selected queue "
                    "(validBits={}, periodNs={}); running in safe no-op mode",
                    m_timestampValidBits, m_timestampPeriodNs);
        m_initialized = true;
        return true;
    }

    m_slots.resize(m_framesInFlight);
    for (uint32_t i = 0; i < m_framesInFlight; ++i) {
        vk::QueryPoolCreateInfo poolInfo{};
        poolInfo.setQueryType(vk::QueryType::eTimestamp);
        poolInfo.setQueryCount(m_maxTimestampsPerFrame);

        vk::Result res = m_device.createQueryPool(&poolInfo, nullptr, &m_slots[i].queryPool);
        if (res != vk::Result::eSuccess) {
            SPDLOG_ERROR("GpuProfiler: createQueryPool failed for frame slot {}: {}",
                         i, vk::to_string(res));
            destroyPools(m_device);
            m_device      = vk::Device();
            m_supported   = false;
            m_initialized = false;
            return false;
        }
        m_slots[i].scopes.reserve(m_maxTimestampsPerFrame / 2u);
        m_slots[i].openStack.reserve(16u);
    }

    m_initialized = true;
    SPDLOG_INFO("GpuProfiler: Initialized ({} frames-in-flight, {} timestamps/frame, period={}ns, validBits={})",
                m_framesInFlight, m_maxTimestampsPerFrame, m_timestampPeriodNs, m_timestampValidBits);
    return true;
}

void GpuProfiler::cleanup(VulkanContext& context) {
    if (!m_initialized) {
        return;
    }

    if (context.isInitialized() && context.getDevice()) {
        context.waitIdle();
    }

    vk::Device dev = context.getDevice() ? context.getDevice() : m_device;
    destroyPools(dev);

    m_device                = vk::Device();
    m_framesInFlight        = 0u;
    m_maxTimestampsPerFrame = 0u;
    m_timestampPeriodNs     = 0.0f;
    m_timestampValidBits    = 0u;
    m_totalGpuMs            = 0.0;
    m_lastResults.clear();
    m_supported   = false;
    m_initialized = false;
}

void GpuProfiler::beginFrame(vk::CommandBuffer cmd, uint32_t frameIdx) {
    if (!m_initialized || !m_supported || !cmd || m_slots.empty()) {
        return;
    }

    FrameSlot& slot = m_slots[frameIdx % m_framesInFlight];
    cmd.resetQueryPool(slot.queryPool, 0u, m_maxTimestampsPerFrame);
    slot.scopes.clear();
    slot.openStack.clear();
    slot.nextQuery  = 0u;
    slot.frameBegun = true;
    slot.submitted  = false;
}

void GpuProfiler::markFrameSubmitted(uint32_t frameIdx) {
    if (!m_initialized || !m_supported || m_slots.empty()) {
        return;
    }
    FrameSlot& slot = m_slots[frameIdx % m_framesInFlight];
    if (slot.frameBegun) {
        slot.submitted = true;
    }
}

void GpuProfiler::cancelFrame(uint32_t frameIdx) {
    if (!m_initialized || !m_supported || m_slots.empty()) {
        return;
    }
    FrameSlot& slot = m_slots[frameIdx % m_framesInFlight];
    slot.scopes.clear();
    slot.openStack.clear();
    slot.nextQuery  = 0u;
    slot.frameBegun = false;
    slot.submitted  = false;
}

void GpuProfiler::beginScope(vk::CommandBuffer cmd, uint32_t frameIdx, std::string_view name) {
    if (!m_initialized || !m_supported || !cmd || m_slots.empty()) {
        return;
    }

    FrameSlot& slot = m_slots[frameIdx % m_framesInFlight];
    if (!slot.frameBegun) {
        return;
    }

    // Reserve enough slots so all currently open scopes plus this new scope can close cleanly
    const uint32_t neededQueries =
        slot.nextQuery + static_cast<uint32_t>(slot.openStack.size()) + 2u;
    if (neededQueries > m_maxTimestampsPerFrame) {
        return;
    }

    const uint32_t startQuery = slot.nextQuery++;
    cmd.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, slot.queryPool, startQuery);

    RecordedScope scope{};
    scope.name       = std::string(name);
    scope.startQuery = startQuery;
    scope.endQuery   = UINT32_MAX;
    scope.depth      = static_cast<uint32_t>(slot.openStack.size());

    const uint32_t scopeIndex = static_cast<uint32_t>(slot.scopes.size());
    slot.scopes.push_back(std::move(scope));
    slot.openStack.push_back(scopeIndex);
}

void GpuProfiler::endScope(vk::CommandBuffer cmd, uint32_t frameIdx, std::string_view name) {
    if (!m_initialized || !m_supported || !cmd || m_slots.empty()) {
        return;
    }

    FrameSlot& slot = m_slots[frameIdx % m_framesInFlight];
    if (!slot.frameBegun || slot.openStack.empty() || slot.nextQuery >= m_maxTimestampsPerFrame) {
        return;
    }

    // Match top of stack first (standard LIFO nesting), falling back to reverse scan
    size_t stackPos = slot.openStack.size() - 1u;
    if (!name.empty() && slot.scopes[slot.openStack[stackPos]].name != name) {
        bool found = false;
        for (size_t i = slot.openStack.size(); i > 0u; --i) {
            if (slot.scopes[slot.openStack[i - 1u]].name == name) {
                stackPos = i - 1u;
                found = true;
                break;
            }
        }
        if (!found) {
            return;
        }
    }

    const uint32_t scopeIndex = slot.openStack[stackPos];
    slot.openStack.erase(slot.openStack.begin() + static_cast<std::ptrdiff_t>(stackPos));

    const uint32_t endQuery = slot.nextQuery++;
    cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, slot.queryPool, endQuery);
    slot.scopes[scopeIndex].endQuery = endQuery;
}

double GpuProfiler::ticksToMs(uint64_t startTick, uint64_t endTick) const {
    const uint64_t mask = (m_timestampValidBits >= 64u)
                              ? ~uint64_t{0}
                              : ((uint64_t{1} << m_timestampValidBits) - 1u);
    const uint64_t s = startTick & mask;
    const uint64_t e = endTick & mask;
    const uint64_t delta = (e - s) & mask;

    // Guard against tiny out-of-order hardware counter inversions wrapping near mask max
    const uint64_t halfRange = (m_timestampValidBits >= 64u)
                                   ? (uint64_t{1} << 63u)
                                   : (uint64_t{1} << (m_timestampValidBits - 1u));
    if (delta >= halfRange) {
        return 0.0;
    }

    return static_cast<double>(delta) * static_cast<double>(m_timestampPeriodNs) * 1e-6;
}

std::vector<GpuPassTiming> GpuProfiler::collectResults(vk::Device device,
                                                       uint32_t frameIdx,
                                                       double* outTotalGpuMs,
                                                       bool waitForResults) {
    std::vector<GpuPassTiming> results;
    if (outTotalGpuMs) {
        *outTotalGpuMs = 0.0;
    }

    if (!m_initialized || !m_supported || !device || m_slots.empty()) {
        m_totalGpuMs = 0.0;
        m_lastResults.clear();
        return results;
    }

    FrameSlot& slot = m_slots[frameIdx % m_framesInFlight];
    if (!slot.frameBegun || slot.nextQuery == 0u || slot.scopes.empty()) {
        m_totalGpuMs = 0.0;
        m_lastResults.clear();
        return results;
    }
    if (m_requireExplicitSubmit && !slot.submitted) {
        // Never issue VK_QUERY_RESULT_WAIT_BIT on a query pool whose command buffer was not submitted
        return results;
    }

    const uint32_t queryCount = slot.nextQuery;
    std::vector<uint64_t> ticks(queryCount, 0ull);
    std::vector<bool>     available(queryCount, false);

    if (waitForResults) {
        VkResult rawRes = vkGetQueryPoolResults(
            static_cast<VkDevice>(device),
            static_cast<VkQueryPool>(slot.queryPool),
            0u,
            queryCount,
            ticks.size() * sizeof(uint64_t),
            ticks.data(),
            sizeof(uint64_t),
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        if (rawRes != VK_SUCCESS) {
            SPDLOG_WARN("GpuProfiler::collectResults: vkGetQueryPoolResults returned {}",
                        static_cast<int>(rawRes));
            return results;
        }
        std::fill(available.begin(), available.end(), true);
    } else {
        std::vector<uint64_t> pairs(static_cast<size_t>(queryCount) * 2u, 0ull);
        VkResult rawRes = vkGetQueryPoolResults(
            static_cast<VkDevice>(device),
            static_cast<VkQueryPool>(slot.queryPool),
            0u,
            queryCount,
            pairs.size() * sizeof(uint64_t),
            pairs.data(),
            sizeof(uint64_t) * 2u,
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if (rawRes != VK_SUCCESS && rawRes != VK_NOT_READY) {
            SPDLOG_WARN("GpuProfiler::collectResults: vkGetQueryPoolResults returned {}",
                        static_cast<int>(rawRes));
            return results;
        }
        for (uint32_t i = 0; i < queryCount; ++i) {
            ticks[i]     = pairs[static_cast<size_t>(i) * 2u];
            available[i] = (pairs[static_cast<size_t>(i) * 2u + 1u] != 0ull);
        }
    }

    results.reserve(slot.scopes.size());
    bool     hasSpan       = false;
    uint64_t earliestStart = 0ull;
    uint64_t latestEnd     = 0ull;
    double   rootSumMs     = 0.0;

    for (const auto& sc : slot.scopes) {
        if (sc.startQuery >= queryCount || sc.endQuery >= queryCount ||
            !available[sc.startQuery] || !available[sc.endQuery]) {
            continue;
        }

        const uint64_t startTick = ticks[sc.startQuery];
        const uint64_t endTick   = ticks[sc.endQuery];
        const double   durMs     = ticksToMs(startTick, endTick);

        results.push_back(GpuPassTiming{sc.name, durMs, sc.depth});

        if (sc.depth == 0u) {
            rootSumMs += durMs;
        }

        if (!hasSpan) {
            earliestStart = startTick;
            latestEnd     = endTick;
            hasSpan       = true;
        } else {
            if (ticksToMs(startTick, earliestStart) > 0.0) {
                earliestStart = startTick;
            }
            if (ticksToMs(latestEnd, endTick) > 0.0) {
                latestEnd = endTick;
            }
        }
    }

    const double spanMs = hasSpan ? ticksToMs(earliestStart, latestEnd) : 0.0;
    m_totalGpuMs        = (spanMs > 0.0) ? spanMs : rootSumMs;
    m_lastResults       = results;

    if (outTotalGpuMs) {
        *outTotalGpuMs = m_totalGpuMs;
    }
    return results;
}

} // namespace usd_vk
