#pragma once

#include "render/vulkan_buffer.hpp"

#include <vulkan/vulkan.hpp>
#include <vk_mem_alloc.h>
#include <glm/glm.hpp>

#include <array>
#include <cstdint>
#include <vector>

namespace usd_vk {

class VulkanContext;

struct VolumetricSettings {
    glm::vec3 scatteringAlbedo{0.85f, 0.88f, 0.92f};
    glm::vec3 emissionTint{1.0f, 0.65f, 0.25f};
    float     densityScale    = 1.0f;
    float     emissionScale   = 1.0f;
    float     absorptionScale = 0.1f;
    float     extinctionScale = 1.0f;
    float     anisotropyG     = 0.55f;
    float     jitterStrength  = 1.0f;
    uint32_t  stepCount       = 32u;
};

/**
 * @brief Volumetric 3D raymarching compute pass (`src/shaders/gi/volumetric_raymarch.comp`).
 *
 * Uploads 3D `VK_FORMAT_R16_SFLOAT` density and emission voxel grids via VMA with a linear
 * clamp-to-border sampler and composites Beer-Lambert + Henyey-Greenstein single-scattered
 * radiance and emissive volumetric glow into a linear `rgba16f` HDR storage image.
 */
class VolumetricPass {
public:
    VolumetricPass() = default;
    ~VolumetricPass();

    VolumetricPass(const VolumetricPass&) = delete;
    VolumetricPass& operator=(const VolumetricPass&) = delete;
    VolumetricPass(VolumetricPass&&) = delete;
    VolumetricPass& operator=(VolumetricPass&&) = delete;

    bool initialize(VulkanContext& context);
    void cleanup(VulkanContext& context);

    bool isInitialized() const { return m_initialized; }
    bool hasVolumeData() const { return m_hasVolumeData; }

    /**
     * @brief Upload 3D float density and optional emission grids into `R16_SFLOAT` 3D textures.
     *
     * Grid layout is X-major: `index = (z * dimY + y) * dimX + x`.
     * Passing an empty `emission` vector initializes the emission 3D texture to zeros.
     */
    bool uploadVolumeData(VulkanContext& context,
                          uint32_t dimX,
                          uint32_t dimY,
                          uint32_t dimZ,
                          const std::vector<float>& density,
                          const std::vector<float>& emission,
                          const glm::vec3& worldMin,
                          const glm::vec3& worldMax);

    void setSettings(const VolumetricSettings& settings) { m_settings = settings; }
    const VolumetricSettings& getSettings() const { return m_settings; }

    void setWorldBounds(const glm::vec3& worldMin, const glm::vec3& worldMax) {
        m_worldMin = worldMin;
        m_worldMax = worldMax;
    }
    const glm::vec3& getWorldMin() const { return m_worldMin; }
    const glm::vec3& getWorldMax() const { return m_worldMax; }
    glm::uvec3 getVolumeDimensions() const { return m_dimensions; }

    vk::ImageView getDensityView() const { return m_densityTex.view; }
    vk::ImageView getEmissionView() const { return m_emissionTex.view; }
    vk::Sampler   getSampler() const { return m_linearBorderSampler; }

    /**
     * @brief Record depth-aware 3D volumetric raymarching into `hdrColorStorageView`.
     *
     * Expects `hdrColorStorageView` (`eR16G16B16A16Sfloat`) in `eGeneral` layout and
     * `depthView` in `eShaderReadOnlyOptimal` layout. Emits a compute write -> shader/transfer
     * read memory barrier after dispatching.
     */
    void recordRaymarch(vk::CommandBuffer cmd,
                        vk::ImageView hdrColorStorageView,
                        vk::ImageView depthView,
                        const glm::mat4& invViewProj,
                        const glm::vec3& cameraPos,
                        const glm::vec3& lightDir,
                        const glm::vec3& lightColor,
                        uint32_t width,
                        uint32_t height,
                        uint32_t frameIndex = 0u);

private:
    static constexpr uint32_t kDescriptorRingSize = 8u;

    struct VolumeTexture3D {
        vk::Image     image;
        vk::ImageView view;
        VmaAllocation allocation = VK_NULL_HANDLE;
        vk::Extent3D  extent{0u, 0u, 0u};
    };

    bool createSamplers(VulkanContext& context);
    bool createPipelineAndDescriptors(VulkanContext& context);
    bool createAndUploadTexture3D(VulkanContext& context,
                                  uint32_t dimX,
                                  uint32_t dimY,
                                  uint32_t dimZ,
                                  const std::vector<uint16_t>& halfData,
                                  VolumeTexture3D& outTex);
    void destroyTexture3D(VolumeTexture3D& tex);

    vk::Device    m_device;
    VmaAllocator  m_allocator = VK_NULL_HANDLE;

    vk::Sampler             m_linearBorderSampler;
    vk::Sampler             m_depthSampler;
    vk::DescriptorSetLayout m_descriptorSetLayout;
    vk::DescriptorPool      m_descriptorPool;
    std::array<vk::DescriptorSet, kDescriptorRingSize> m_descriptorSets{};
    std::array<UniformBuffer, kDescriptorRingSize>     m_uniformBuffers{};
    std::array<void*, kDescriptorRingSize>             m_uniformMapped{};
    vk::PipelineLayout      m_pipelineLayout;
    vk::Pipeline            m_pipeline;

    VolumeTexture3D m_densityTex;
    VolumeTexture3D m_emissionTex;

    VolumetricSettings m_settings{};
    glm::vec3          m_worldMin{-1.0f, -1.0f, -1.0f};
    glm::vec3          m_worldMax{1.0f, 1.0f, 1.0f};
    glm::uvec3         m_dimensions{0u, 0u, 0u};
    uint32_t           m_ringCursor    = 0u;
    bool               m_hasVolumeData = false;
    bool               m_initialized   = false;
};

} // namespace usd_vk
