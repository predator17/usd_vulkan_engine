#pragma once

#include "render/vulkan_buffer.hpp"

#include <glm/glm.hpp>
#include <vulkan/vulkan.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace usd_vk {

class VulkanContext;

inline constexpr uint32_t kCullFlagAlwaysVisible = 1u;

/**
 * @brief Per-draw world-space bounding box and indirect draw metadata uploaded to GPU.
 *
 * Exact std430 layout matching `src/shaders/gi/frustum_cull.comp` (48 bytes).
 */
struct alignas(16) GpuCullInstance {
    glm::vec3 aabbMin{0.0f};
    uint32_t indexCount = 0u;
    glm::vec3 aabbMax{0.0f};
    uint32_t firstIndex = 0u;
    int32_t vertexOffset = 0;
    uint32_t instanceIndex = 0u; // Compacted into VkDrawIndexedIndirectCommand::firstInstance
    uint32_t instanceCount = 1u; // Compacted into VkDrawIndexedIndirectCommand::instanceCount
    uint32_t flags = 0u;         // Bit 0 = kCullFlagAlwaysVisible
};

static_assert(std::is_trivially_copyable_v<GpuCullInstance>);
static_assert(sizeof(GpuCullInstance) == 48);
static_assert(offsetof(GpuCullInstance, aabbMin) == 0);
static_assert(offsetof(GpuCullInstance, indexCount) == 12);
static_assert(offsetof(GpuCullInstance, aabbMax) == 16);
static_assert(offsetof(GpuCullInstance, firstIndex) == 28);
static_assert(offsetof(GpuCullInstance, vertexOffset) == 32);
static_assert(offsetof(GpuCullInstance, instanceIndex) == 36);
static_assert(offsetof(GpuCullInstance, instanceCount) == 40);
static_assert(offsetof(GpuCullInstance, flags) == 44);

struct GpuCullScratchEntry {
    uint32_t value = 0u;
};

static_assert(std::is_trivially_copyable_v<GpuCullScratchEntry>);
static_assert(sizeof(GpuCullScratchEntry) == 4);
static_assert(offsetof(GpuCullScratchEntry, value) == 0);

struct GpuCullStats {
    uint32_t totalInstances = 0u;
    uint32_t visibleInstances = 0u;
    uint32_t culledInstances = 0u;
};

/**
 * @brief GPU compute frustum culler with atomic draw-command stream compaction.
 *
 * Dispatches `src/shaders/gi/frustum_cull.comp` against 6 Gribb-Hartmann frustum planes
 * (Vulkan [0, 1] depth clip space) and compacts surviving draws into a `VkDrawIndexedIndirectCommand`
 * SSBO + atomic `uint32_t` count buffer ready for `vkCmdDrawIndexedIndirectCount`.
 */
class GpuFrustumCuller {
public:
    GpuFrustumCuller() = default;
    ~GpuFrustumCuller();

    GpuFrustumCuller(const GpuFrustumCuller&) = delete;
    GpuFrustumCuller& operator=(const GpuFrustumCuller&) = delete;
    GpuFrustumCuller(GpuFrustumCuller&&) = delete;
    GpuFrustumCuller& operator=(GpuFrustumCuller&&) = delete;

    bool initialize(VulkanContext& context, uint32_t initialCapacity = 1024u, uint32_t framesInFlight = 2u);
    void cleanup(VulkanContext& context);

    bool isInitialized() const { return m_initialized; }

    /**
     * @brief Stage candidate draw instances in CPU mirror for lazy per-slot GPU copy inside
     *        `recordCull()` (0 waitIdle / 0 single-time submits when within existing capacity).
     */
    bool stageInstances(VulkanContext& context, const std::vector<GpuCullInstance>& instances);

    /**
     * @brief Compatibility wrapper forwarding to `stageInstances()`.
     */
    bool uploadInstances(VulkanContext& context, const std::vector<GpuCullInstance>& instances);

    /**
     * @brief Record any pending lazy instance staging copy, count reset, compute culling dispatch,
     *        and indirect-draw/transfer memory barrier into `frameSlot`'s ring-buffered buffers.
     */
    void recordCull(vk::CommandBuffer cmd, const glm::mat4& viewProj, bool enableCulling = true,
                    uint32_t frameSlot = 0u);

    /**
     * @brief Mark `frameSlot`'s staged instance copy as unsubmitted (e.g. if queue submission failed),
     *        ensuring the next `recordCull()` on `frameSlot` re-uploads the latest staged instances.
     */
    void invalidateSlotUpload(uint32_t frameSlot);

    vk::Buffer getIndirectBuffer(uint32_t frameSlot = 0u) const {
        return m_indirectBuffers.empty() ? vk::Buffer() : m_indirectBuffers[frameSlot % m_framesInFlight].getBuffer();
    }
    vk::Buffer getDrawCountBuffer(uint32_t frameSlot = 0u) const {
        return m_countBuffers.empty() ? vk::Buffer() : m_countBuffers[frameSlot % m_framesInFlight].getBuffer();
    }
    uint32_t getMaxDrawCount() const { return m_instanceCount; }
    uint32_t getInstanceCount() const { return m_instanceCount; }
    uint32_t getCapacity() const { return m_capacity; }
    uint32_t getFramesInFlight() const { return m_framesInFlight; }
    uint64_t getStagedGeneration() const { return m_stagedGeneration; }
    uint64_t getSlotUploadedGeneration(uint32_t frameSlot) const {
        return m_slotUploadedGen.empty() ? 0u : m_slotUploadedGen[frameSlot % m_framesInFlight];
    }

    /**
     * @brief Synchronously read back the visible draw count from GPU for telemetry/testing.
     */
    GpuCullStats readbackStats(VulkanContext& context, uint32_t frameSlot = 0u) const;

    /**
     * @brief Synchronously read back the compacted `VkDrawIndexedIndirectCommand` entries.
     */
    std::vector<VkDrawIndexedIndirectCommand> readbackIndirectCommands(VulkanContext& context,
                                                                       uint32_t frameSlot = 0u) const;

    /**
     * @brief Extract 6 normalized inward-pointing frustum planes from `proj * view`
     *        using Gribb-Hartmann extraction for Vulkan [0, 1] Z clip space.
     */
    static std::array<glm::vec4, 6> extractFrustumPlanes(const glm::mat4& viewProj);

    /**
     * @brief Analytical CPU AABB-vs-frustum test matching `frustum_cull.comp`.
     */
    static bool isAabbVisible(const std::array<glm::vec4, 6>& planes, const glm::vec3& aabbMin,
                              const glm::vec3& aabbMax);

private:
    bool ensureBufferCapacity(VulkanContext& context, uint32_t requiredCount);
    bool createPipeline(VulkanContext& context);
    void updateDescriptors();

    vk::Device m_device;
    VmaAllocator m_allocator = VK_NULL_HANDLE;
    vk::DescriptorSetLayout m_descriptorSetLayout;
    vk::DescriptorPool m_descriptorPool;
    std::vector<vk::DescriptorSet> m_descriptorSets;
    vk::PipelineLayout m_pipelineLayout;
    vk::Pipeline m_pipeline;

    std::vector<VulkanBuffer> m_instanceBuffers;
    std::vector<VulkanBuffer> m_instanceStagingBuffers;
    std::vector<void*> m_instanceStagingMapped;
    std::vector<uint64_t> m_slotUploadedGen;
    std::vector<GpuCullInstance> m_stagedInstances;
    std::vector<VulkanBuffer> m_indirectBuffers;
    std::vector<VulkanBuffer> m_countBuffers;
    std::vector<VulkanBuffer> m_scratchBuffers;
    std::vector<uint32_t> m_concurrentQueueFamilies;

    uint32_t m_framesInFlight = 1u;
    uint32_t m_capacity = 0u;
    uint32_t m_instanceCount = 0u;
    uint64_t m_stagedGeneration = 0u;
    bool m_initialized = false;
};

} // namespace usd_vk
