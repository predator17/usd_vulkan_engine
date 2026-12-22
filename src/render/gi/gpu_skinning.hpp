#pragma once

#include "render/gi/gi_types.hpp"
#include "render/vulkan_buffer.hpp"

#include <vulkan/vulkan.hpp>
#include <glm/glm.hpp>

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace usd_vk {

class VulkanContext;

/**
 * @brief Per-vertex 4-bone skeletal skinning weights and joint indices.
 *
 * Exact std430 layout matching `src/shaders/gi/skel_skin.comp` (32 bytes).
 */
struct alignas(16) GpuSkinInfluence {
    glm::uvec4 jointIndices{0u, 0u, 0u, 0u};
    glm::vec4  jointWeights{1.0f, 0.0f, 0.0f, 0.0f};
};

static_assert(std::is_trivially_copyable_v<GpuSkinInfluence>);
static_assert(sizeof(GpuSkinInfluence) == 32);
static_assert(offsetof(GpuSkinInfluence, jointIndices) == 0);
static_assert(offsetof(GpuSkinInfluence, jointWeights) == 16);

/**
 * @brief GPU compute linear-blend skinning (LBS) dispatcher (`src/shaders/gi/skel_skin.comp`).
 *
 * Transforms rest positions, inverse-transpose normals, and handedness-preserving tangents
 * directly into each prototype's live `GpuVertex` vertex buffer, followed by a compute ->
 * vertex-input / BLAS-build memory barrier so G-buffer rendering and `AccelStructureManager::refitPrototypeBLAS()`
 * immediately observe freshly skinned vertices.
 */
class GpuSkinner {
public:
    GpuSkinner() = default;
    ~GpuSkinner();

    GpuSkinner(const GpuSkinner&) = delete;
    GpuSkinner& operator=(const GpuSkinner&) = delete;
    GpuSkinner(GpuSkinner&&) = delete;
    GpuSkinner& operator=(GpuSkinner&&) = delete;

    bool initialize(VulkanContext& context, uint32_t maxSkinnedMeshes = 128u, uint32_t framesInFlight = 2u);
    void cleanup(VulkanContext& context);

    bool isInitialized() const { return m_initialized; }

    /**
     * @brief Register a skinned prototype mesh with rest vertices, 4-bone influences, and
     *        caller-owned destination GPU vertex buffer (`eStorageBuffer` required).
     */
    bool registerSkinnedMesh(VulkanContext& context,
                             uint32_t prototypeId,
                             const std::vector<GpuVertex>& restVertices,
                             const std::vector<glm::uvec4>& jointIndices,
                             const std::vector<glm::vec4>& jointWeights,
                             vk::Buffer targetVertexBuffer,
                             uint32_t maxJoints = 256u);

    void unregisterSkinnedMesh(VulkanContext& context, uint32_t prototypeId);
    void clearMeshes(VulkanContext& context);

    /**
     * @brief Upload current frame's skinning joint matrices (`skinMat = worldJoint * invBind`)
     *        for `prototypeId` via ring-buffered persistently mapped host-visible SSBO.
     */
    bool uploadJointMatrices(VulkanContext& context,
                             uint32_t prototypeId,
                             const std::vector<glm::mat4>& matrices,
                             uint32_t frameSlot = 0u);

    /**
     * @brief Record compute skinning dispatches for all registered skinned prototypes and emit
     *        the compute -> vertex-input / fragment / acceleration-structure-build memory barrier.
     */
    void recordSkinning(vk::CommandBuffer cmd, uint32_t frameSlot = 0u);

    /**
     * @brief Record compute skinning dispatch + barrier for a single prototype.
     */
    void recordSkinningForPrototype(vk::CommandBuffer cmd, uint32_t prototypeId, uint32_t frameSlot = 0u);

    bool hasSkinnedMesh(uint32_t prototypeId) const;
    uint32_t getRegisteredMeshCount() const { return static_cast<uint32_t>(m_meshes.size()); }
    std::vector<uint32_t> getRegisteredPrototypeIds() const;

private:
    struct JointSlot {
        VulkanBuffer      jointMatrixBuffer;
        vk::DescriptorSet descriptorSet;
        uint32_t          jointCapacity = 0u;
        uint32_t          jointCount    = 0u;
        void*             mappedJoints  = nullptr;
    };

    struct SkinnedMeshEntry {
        VulkanBuffer           restVertexBuffer;
        VulkanBuffer           influenceBuffer;
        vk::Buffer             targetVertexBuffer;
        uint32_t               vertexCount = 0u;
        std::vector<JointSlot> slots;
    };

    bool createPipeline(VulkanContext& context);
    bool writeMeshSlotDescriptors(SkinnedMeshEntry& entry, uint32_t slotIdx);
    void emitPreSkinningBarrier(vk::CommandBuffer cmd) const;
    void emitPostSkinningBarrier(vk::CommandBuffer cmd) const;

    vk::Device              m_device;
    vk::DescriptorSetLayout m_descriptorSetLayout;
    vk::DescriptorPool      m_descriptorPool;
    vk::PipelineLayout      m_pipelineLayout;
    vk::Pipeline            m_pipeline;

    std::unordered_map<uint32_t, SkinnedMeshEntry> m_meshes;
    uint32_t m_maxSkinnedMeshes = 0u;
    uint32_t m_framesInFlight   = 1u;
    bool     m_rtSupported      = false;
    bool     m_initialized      = false;
};

} // namespace usd_vk
