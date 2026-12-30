#pragma once

#include <glm/glm.hpp>
#include <vk_mem_alloc.h>
#include <vulkan/vulkan.hpp>

#include <array>
#include <cstdint>
#include <string>

namespace usd_vk {

class VulkanContext;

// ============================================================================
// Pluggable Upscaler Backend Interface & Configuration
// ============================================================================

enum class UpscalerBackend : uint8_t { None = 0, BuiltinTAAU = 1, DLSS = 2, FSR = 3, XeSS = 4 };

struct UpscalerConfig {
    UpscalerBackend backend = UpscalerBackend::BuiltinTAAU;
    float renderScale = 1.0f; // Clamped to [0.5, 1.0]
    float sharpness = 0.25f;  // Clamped to [0.0, 1.0]
    bool enableRCAS = true;
};

/**
 * @brief GPU Temporal Super-Resolution Upscaler (Built-in Vulkan 1.3 TAAU + RCAS)
 *        with pluggable runtime backend capability discovery (`DLSS`/`FSR`/`XeSS` hooks
 *        with automatic fallback to `BuiltinTAAU`).
 *
 * Input layout contract for `recordUpscale(...)`:
 *  - `inputColorHDR`: render-resolution linear HDR image view in `eShaderReadOnlyOptimal`
 *  - `depthView`: render-resolution hardware depth (`D32_SFLOAT` / `R32_SFLOAT`, `[0,1]`) in `eShaderReadOnlyOptimal`
 *  - `motionVectorsView`: render-resolution screen UV velocity (`currUV - prevUV` in `.xy`) in `eShaderReadOnlyOptimal`
 *  - `emissiveMatIdView` (optional): render-resolution `R32G32B32A32_SFLOAT` G-Buffer view in `eShaderReadOnlyOptimal`
 *    whose `.a` packs `CURVE_MATID_BIT (0x00800000u)` for exact sub-pixel curve stabilization without blurring text.
 *
 * Output contract:
 *  - `getOutputImage()` / `getOutputImageView()` is a display-resolution `R16G16B16A16_SFLOAT`
 *    linear HDR image left in `eShaderReadOnlyOptimal` after `recordUpscale(...)` completes.
 */
class TemporalUpscaler {
public:
    static constexpr uint32_t kJitterPhaseCount = 16u;
    static constexpr uint32_t kDescriptorRingSize = 8u;
    static constexpr uint32_t kAdaptiveFloorRefWidth = 1280u;
    static constexpr uint32_t kAdaptiveFloorRefHeight = 720u;

    TemporalUpscaler() = default;
    ~TemporalUpscaler();

    TemporalUpscaler(const TemporalUpscaler&) = delete;
    TemporalUpscaler& operator=(const TemporalUpscaler&) = delete;

    // Runtime backend capability discovery
    static bool isBackendAvailable(UpscalerBackend backend);
    static UpscalerBackend resolveEffectiveBackend(UpscalerBackend requested);
    static const char* getBackendName(UpscalerBackend backend);
    static float computeEffectiveRenderScale(uint32_t displayW, uint32_t displayH, float renderScale);
    static vk::Extent2D computeRenderExtent(uint32_t displayW, uint32_t displayH, float renderScale);

    // Halton (2, 3) 16-phase sub-pixel camera jitter
    static glm::vec2 computeJitterPixels(uint32_t frameIndex);
    static glm::vec2 computeJitterNDC(uint32_t frameIndex, uint32_t renderW, uint32_t renderH);

    /**
     * @brief Allocate GPU images, samplers, descriptors, and compute pipelines for upscaling.
     */
    bool initialize(VulkanContext& ctx, uint32_t renderW, uint32_t renderH, uint32_t displayW, uint32_t displayH,
                    const UpscalerConfig& config = {});

    /**
     * @brief Reallocate display-resolution history and RCAS targets for new render/display extents.
     *        Automatically resets temporal history.
     */
    bool resize(VulkanContext& ctx, uint32_t renderW, uint32_t renderH, uint32_t displayW, uint32_t displayH);

    /**
     * @brief Mark temporal history invalid so the next `recordUpscale(...)` starts fresh.
     */
    void resetHistory();

    void setConfig(const UpscalerConfig& config);
    const UpscalerConfig& getConfig() const { return m_config; }
    UpscalerBackend getActiveBackend() const { return m_activeBackend; }

    /**
     * @brief Record the TAAU temporal super-resolution + optional RCAS sharpening compute passes.
     * @param cmd Active command buffer.
     * @param inputColorHDR Render-resolution HDR color input image view.
     * @param depthView Render-resolution depth buffer view.
     * @param motionVectorsView Render-resolution motion-vector + geometric-normal buffer view.
     * @param frameIndex Monotonic frame index used for Halton jitter & history ping-pong.
     * @param sharpness Optional RCAS sharpening strength in `[0, 1]`.
     * @param emissiveMatIdView Optional render-resolution emissive/material-ID view carrying curve flags.
     * @param bypassTemporal When true (e.g. instantaneous `DebugView::MotionVectors`), perform
     *        render->display reconstruction without temporal blending or RCAS sharpening.
     * @param sceneDynamic When true, keep temporal accumulation responsive for moving cameras/animation/lights.
     * @param lightsChanged When true, immediately clamp accumulated confidence so lighting edits converge cleanly.
     */
    void recordUpscale(vk::CommandBuffer cmd, vk::ImageView inputColorHDR, vk::ImageView depthView,
                       vk::ImageView motionVectorsView, uint32_t frameIndex, float sharpness = 0.25f,
                       vk::ImageView emissiveMatIdView = vk::ImageView(), bool bypassTemporal = false,
                       bool sceneDynamic = false, bool lightsChanged = false);

    vk::Image getOutputImage() const { return m_lastOutputImage; }
    vk::ImageView getOutputImageView() const { return m_lastOutputView; }
    vk::Extent2D getRenderExtent() const { return m_renderExtent; }
    vk::Extent2D getDisplayExtent() const { return m_displayExtent; }
    bool isInitialized() const { return m_initialized; }

    void cleanup(VulkanContext& ctx);

private:
    struct InternalImage {
        vk::Image image;
        VmaAllocation allocation = VK_NULL_HANDLE;
        vk::ImageView view;
        uint32_t width = 0;
        uint32_t height = 0;

        bool valid() const {
            return static_cast<bool>(image) && allocation != VK_NULL_HANDLE && static_cast<bool>(view);
        }
    };

    bool createSamplers();
    bool createDescriptors();
    bool createPipelines(VulkanContext& ctx);
    bool createDisplayImages(VulkanContext& ctx, uint32_t displayW, uint32_t displayH);
    void destroyDisplayImages();
    void updateRcasDescriptorSets();

    bool createImage2D(uint32_t width, uint32_t height, InternalImage& outImg);
    void destroyImage2D(InternalImage& img);

    vk::ShaderModule loadComputeShader(const std::string& relGlslPath, const std::string& relSpvPath) const;

    void destroyAllInternal();

    vk::Device m_device;
    VmaAllocator m_allocator = VK_NULL_HANDLE;

    UpscalerConfig m_config{};
    UpscalerBackend m_activeBackend = UpscalerBackend::BuiltinTAAU;

    vk::Extent2D m_renderExtent{0, 0};
    vk::Extent2D m_displayExtent{0, 0};

    vk::Sampler m_linearSampler;
    vk::Sampler m_nearestSampler;

    // Ping-pong display-resolution R16G16B16A16_SFLOAT history + RCAS sharpened output
    std::array<InternalImage, 2> m_history;
    InternalImage m_rcasOutput;

    vk::DescriptorPool m_descriptorPool;
    vk::DescriptorSetLayout m_upscaleSetLayout;
    vk::DescriptorSetLayout m_rcasSetLayout;

    std::array<vk::DescriptorSet, kDescriptorRingSize> m_upscaleSets;
    std::array<vk::DescriptorSet, 2> m_rcasSets;

    vk::PipelineLayout m_upscalePipelineLayout;
    vk::Pipeline m_upscalePipeline;
    vk::PipelineLayout m_rcasPipelineLayout;
    vk::Pipeline m_rcasPipeline;

    vk::Image m_lastOutputImage;
    vk::ImageView m_lastOutputView;

    uint32_t m_historyParity = 0u;
    uint32_t m_dispatchSerial = 0u;
    bool m_historyResetPending = true;
    bool m_initialized = false;
};

} // namespace usd_vk
