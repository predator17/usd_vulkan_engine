#include "renderer.hpp"
#include "camera/camera.hpp"
#include "core/path_utils.hpp"
#include "gi/lumen_gi_pipeline.hpp"
#include "gi/scene_gpu_bridge.hpp"
#include "scene/scene.hpp"
#include "shader.hpp"
#include "vulkan_context.hpp"
#include "vulkan_pipeline.hpp"
#include "vulkan_swapchain.hpp"

#include <GLFW/glfw3.h>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <spdlog/spdlog.h>
#include <stb_image_write.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <utility>

namespace usd_vk {

namespace {

struct Vertex {
    glm::vec3 pos;
    glm::vec3 color;
    glm::vec3 normal;

    static vk::VertexInputBindingDescription getBindingDescription() {
        return vk::VertexInputBindingDescription(0, sizeof(Vertex), vk::VertexInputRate::eVertex);
    }

    static std::array<vk::VertexInputAttributeDescription, 3> getAttributeDescriptions() {
        std::array<vk::VertexInputAttributeDescription, 3> attributes{};

        attributes[0].setBinding(0);
        attributes[0].setLocation(0);
        attributes[0].setFormat(vk::Format::eR32G32B32Sfloat);
        attributes[0].setOffset(offsetof(Vertex, pos));

        attributes[1].setBinding(0);
        attributes[1].setLocation(1);
        attributes[1].setFormat(vk::Format::eR32G32B32Sfloat);
        attributes[1].setOffset(offsetof(Vertex, color));

        attributes[2].setBinding(0);
        attributes[2].setLocation(2);
        attributes[2].setFormat(vk::Format::eR32G32B32Sfloat);
        attributes[2].setOffset(offsetof(Vertex, normal));

        return attributes;
    }
};

bool isWatchedShaderExtension(const std::filesystem::path& path) {
    const std::string ext = toLowerAscii(path.extension().string());
    return ext == ".vert" || ext == ".frag" || ext == ".comp" || ext == ".glsl";
}

// Exact IEC 61966-2-1 sRGB -> linear selection colors (matching selection_highlight.frag)
constexpr glm::vec4 kPrimaryHighlightLinear{1.000000f, 0.194618f, 0.010330f, 0.95f};   // #FF7A1A
constexpr glm::vec4 kSecondaryHighlightLinear{0.039546f, 0.508881f, 0.938686f, 0.90f}; // #38BDF8

uint8_t evalWireframeInstanceSelection(const SceneInstance& inst, const SelectionSet& selection) {
    if (selection.empty()) {
        return 0u;
    }
    const std::string canonPath = Scene::canonicalPrimPath(inst);
    if (canonPath.empty()) {
        return 0u;
    }
    uint8_t state = 0u;
    const PrimSelectionSummary exact = selection.getPrimSummary(canonPath);
    if (exact.isAnySelected()) {
        if (inst.isPointInstance) {
            if (exact.pointInstanceCount > 0u && selection.contains(canonPath, inst.instanceIndex)) {
                const bool isPrim = exact.containsPrimary && exact.primaryPointInstanceIndex == inst.instanceIndex;
                state = std::max<uint8_t>(state, isPrim ? 2u : 1u);
            }
            if (exact.wholePrimSelected) {
                const bool isPrim = exact.containsPrimary && exact.primaryPointInstanceIndex < 0;
                state = std::max<uint8_t>(state, isPrim ? 2u : 1u);
            }
        } else if (exact.wholePrimSelected) {
            const bool isPrim = exact.containsPrimary && exact.primaryPointInstanceIndex < 0;
            state = std::max<uint8_t>(state, isPrim ? 2u : 1u);
        }
    }
    if (state == 2u) {
        return 2u;
    }

    std::string_view prefix(canonPath);
    while (true) {
        const size_t slash = prefix.find_last_of('/');
        if (slash == std::string_view::npos) {
            break;
        }
        if (slash == 0u) {
            if (prefix.size() > 1u) {
                const PrimSelectionSummary root = selection.getPrimSummary("/");
                if (root.wholePrimSelected) {
                    const bool isPrim = root.containsPrimary && root.primaryPointInstanceIndex < 0;
                    state = std::max<uint8_t>(state, isPrim ? 2u : 1u);
                }
            }
            break;
        }
        prefix = prefix.substr(0u, slash);
        const PrimSelectionSummary anc = selection.getPrimSummary(prefix);
        if (anc.wholePrimSelected) {
            const bool isPrim = anc.containsPrimary && anc.primaryPointInstanceIndex < 0;
            state = std::max<uint8_t>(state, isPrim ? 2u : 1u);
            if (state == 2u) {
                return 2u;
            }
        }
    }
    return state;
}

} // namespace

Renderer::Renderer() = default;

Renderer::~Renderer() {
    if (m_initialized && m_context != nullptr && m_context->isInitialized()) {
        try {
            cleanup(*m_context);
        } catch (...) {
            m_initialized = false;
            m_context = nullptr;
        }
    }
}

Renderer::Renderer(Renderer&& other) noexcept
    : m_context(std::exchange(other.m_context, nullptr)),
      m_renderPass(std::exchange(other.m_renderPass, vk::RenderPass())),
      m_framebuffers(std::move(other.m_framebuffers)), m_commandBuffers(std::move(other.m_commandBuffers)),
      m_imageAvailable(std::move(other.m_imageAvailable)), m_inFlightFences(std::move(other.m_inFlightFences)),
      m_renderFinished(std::move(other.m_renderFinished)), m_imagesInFlight(std::move(other.m_imagesInFlight)),
      m_descriptorSetLayout(std::exchange(other.m_descriptorSetLayout, vk::DescriptorSetLayout())),
      m_descriptorPool(std::exchange(other.m_descriptorPool, vk::DescriptorPool())),
      m_descriptorSets(std::move(other.m_descriptorSets)),
      m_frameUniformBuffers(std::move(other.m_frameUniformBuffers)), m_vertexShader(std::move(other.m_vertexShader)),
      m_fragmentShader(std::move(other.m_fragmentShader)), m_pipeline(std::move(other.m_pipeline)),
      m_wireframePipeline(std::move(other.m_wireframePipeline)),
      m_fillPipelineConfig(std::move(other.m_fillPipelineConfig)),
      m_wireframePipelineConfig(std::move(other.m_wireframePipelineConfig)),
      m_meshBuffers(std::move(other.m_meshBuffers)), m_sceneBridge(std::move(other.m_sceneBridge)),
      m_giPipeline(std::move(other.m_giPipeline)), m_gpuProfiler(std::move(other.m_gpuProfiler)),
      m_asyncCompute(std::move(other.m_asyncCompute)),
      m_profilerSlotRecorded(std::exchange(other.m_profilerSlotRecorded, {})),
      m_lastGraphicsTimelineVal(std::exchange(other.m_lastGraphicsTimelineVal, 0ull)),
      m_giSettings(std::exchange(other.m_giSettings, usd_vk::LumenGISettings{})),
      m_prevNonWireframeMode(std::exchange(other.m_prevNonWireframeMode, usd_vk::RenderMode::LumenGI)),
      m_upscalerConfig(std::exchange(other.m_upscalerConfig, UpscalerConfig{UpscalerBackend::None, 1.0f, 0.25f, true})),
      m_gpuSkinningEnabled(std::exchange(other.m_gpuSkinningEnabled, false)),
      m_gpuCullingEnabled(std::exchange(other.m_gpuCullingEnabled, true)),
      m_gpuCullingOverridden(std::exchange(other.m_gpuCullingOverridden, false)),
      m_materialXLiveShadersEnabled(std::exchange(other.m_materialXLiveShadersEnabled, false)),
      m_volumetricsEnabled(std::exchange(other.m_volumetricsEnabled, true)),
      m_multithreadedRecording(std::exchange(other.m_multithreadedRecording, false)),
      m_asyncComputeEnabled(std::exchange(other.m_asyncComputeEnabled, false)),
      m_upscalerConfigDirty(std::exchange(other.m_upscalerConfigDirty, false)),
      m_cullInstancesDirty(std::exchange(other.m_cullInstancesDirty, true)),
      m_maxTextureDimension(std::exchange(other.m_maxTextureDimension, 0u)),
      m_textureVramBudgetBytes(std::exchange(other.m_textureVramBudgetBytes, 0ull)),
      m_convertExrAcesCgToLinearSrgb(std::exchange(other.m_convertExrAcesCgToLinearSrgb, false)),
      m_shaderHotReloadEnabled(std::exchange(other.m_shaderHotReloadEnabled, false)),
      m_shaderWatchSeeded(std::exchange(other.m_shaderWatchSeeded, false)),
      m_shaderWatchDir(std::move(other.m_shaderWatchDir)),
      m_lastHotReloadPoll(std::exchange(other.m_lastHotReloadPoll, {})),
      m_shaderWriteTimes(std::move(other.m_shaderWriteTimes)),
      m_shaderReloadCount(std::exchange(other.m_shaderReloadCount, 0u)),
      m_lastShaderReloadStatus(std::move(other.m_lastShaderReloadStatus)),
      m_prevViewProj(std::exchange(other.m_prevViewProj, glm::mat4(1.0f))),
      m_prevCameraPos(std::exchange(other.m_prevCameraPos, glm::vec3(0.0f))),
      m_prevCameraForward(std::exchange(other.m_prevCameraForward, glm::vec3(0.0f, 0.0f, -1.0f))),
      m_prevJitterUV(std::exchange(other.m_prevJitterUV, glm::vec2(0.0f))),
      m_hasPrevViewProj(std::exchange(other.m_hasPrevViewProj, false)),
      m_cameraFovY(std::exchange(other.m_cameraFovY, 45.0f)),
      m_cameraNearClip(std::exchange(other.m_cameraNearClip, 0.05f)),
      m_cameraFarClip(std::exchange(other.m_cameraFarClip, 500.0f)), m_scene(std::exchange(other.m_scene, nullptr)),
      m_camera(std::exchange(other.m_camera, nullptr)),
      m_overlayRenderCallback(std::move(other.m_overlayRenderCallback)),
      m_swapchainRecreatedCallback(std::move(other.m_swapchainRecreatedCallback)),
      m_selection(std::move(other.m_selection)),
      m_uploadedSelectionRevision(std::exchange(other.m_uploadedSelectionRevision, UINT64_MAX)),
      m_uploadedMappingRevision(std::exchange(other.m_uploadedMappingRevision, UINT64_MAX)),
      m_selectionMaskWords(std::move(other.m_selectionMaskWords)),
      m_wireframeMeshSelectionState(std::move(other.m_wireframeMeshSelectionState)),
      m_selectionHasAny(std::exchange(other.m_selectionHasAny, false)),
      m_selectionOutlineEnabled(std::exchange(other.m_selectionOutlineEnabled, true)),
      m_selectionMaskDirty(std::exchange(other.m_selectionMaskDirty, true)),
      m_pickResultCallback(std::move(other.m_pickResultCallback)),
      m_pendingPointPicks(std::move(other.m_pendingPointPicks)),
      m_pendingMarqueePicks(std::move(other.m_pendingMarqueePicks)),
      m_inFlightPicks(std::exchange(other.m_inFlightPicks, {})),
      m_currentFrame(std::exchange(other.m_currentFrame, 0u)), m_pendingWidth(std::exchange(other.m_pendingWidth, 0u)),
      m_pendingHeight(std::exchange(other.m_pendingHeight, 0u)),
      m_initialized(std::exchange(other.m_initialized, false)), m_sceneDirty(std::exchange(other.m_sceneDirty, false)),
      m_wireframeSceneDirty(std::exchange(other.m_wireframeSceneDirty, false)),
      m_rtModeDirty(std::exchange(other.m_rtModeDirty, false)),
      m_descriptorsDirty(std::exchange(other.m_descriptorsDirty, true)),
      m_framebufferResized(std::exchange(other.m_framebufferResized, false)),
      m_minimized(std::exchange(other.m_minimized, false)),
      m_wireframeMode(std::exchange(other.m_wireframeMode, false)),
      m_animationPlaying(std::exchange(other.m_animationPlaying, false)) {}

Renderer& Renderer::operator=(Renderer&& other) noexcept {
    if (this != &other) {
        if (m_initialized && m_context != nullptr && m_context->isInitialized()) {
            try {
                cleanup(*m_context);
            } catch (...) {
                m_initialized = false;
                m_context = nullptr;
            }
        }
        m_context = std::exchange(other.m_context, nullptr);
        m_renderPass = std::exchange(other.m_renderPass, vk::RenderPass());
        m_framebuffers = std::move(other.m_framebuffers);
        m_commandBuffers = std::move(other.m_commandBuffers);
        m_imageAvailable = std::move(other.m_imageAvailable);
        m_inFlightFences = std::move(other.m_inFlightFences);
        m_renderFinished = std::move(other.m_renderFinished);
        m_imagesInFlight = std::move(other.m_imagesInFlight);
        m_descriptorSetLayout = std::exchange(other.m_descriptorSetLayout, vk::DescriptorSetLayout());
        m_descriptorPool = std::exchange(other.m_descriptorPool, vk::DescriptorPool());
        m_descriptorSets = std::move(other.m_descriptorSets);
        m_frameUniformBuffers = std::move(other.m_frameUniformBuffers);
        m_vertexShader = std::move(other.m_vertexShader);
        m_fragmentShader = std::move(other.m_fragmentShader);
        m_pipeline = std::move(other.m_pipeline);
        m_wireframePipeline = std::move(other.m_wireframePipeline);
        m_fillPipelineConfig = std::move(other.m_fillPipelineConfig);
        m_wireframePipelineConfig = std::move(other.m_wireframePipelineConfig);
        m_meshBuffers = std::move(other.m_meshBuffers);
        m_sceneBridge = std::move(other.m_sceneBridge);
        m_giPipeline = std::move(other.m_giPipeline);
        m_gpuProfiler = std::move(other.m_gpuProfiler);
        m_asyncCompute = std::move(other.m_asyncCompute);
        m_profilerSlotRecorded = std::exchange(other.m_profilerSlotRecorded, {});
        m_lastGraphicsTimelineVal = std::exchange(other.m_lastGraphicsTimelineVal, 0ull);
        m_giSettings = std::exchange(other.m_giSettings, usd_vk::LumenGISettings{});
        m_prevNonWireframeMode = std::exchange(other.m_prevNonWireframeMode, usd_vk::RenderMode::LumenGI);
        m_upscalerConfig =
            std::exchange(other.m_upscalerConfig, UpscalerConfig{UpscalerBackend::None, 1.0f, 0.25f, true});
        m_gpuSkinningEnabled = std::exchange(other.m_gpuSkinningEnabled, false);
        m_gpuCullingEnabled = std::exchange(other.m_gpuCullingEnabled, true);
        m_gpuCullingOverridden = std::exchange(other.m_gpuCullingOverridden, false);
        m_materialXLiveShadersEnabled = std::exchange(other.m_materialXLiveShadersEnabled, false);
        m_volumetricsEnabled = std::exchange(other.m_volumetricsEnabled, true);
        m_multithreadedRecording = std::exchange(other.m_multithreadedRecording, false);
        m_asyncComputeEnabled = std::exchange(other.m_asyncComputeEnabled, false);
        m_upscalerConfigDirty = std::exchange(other.m_upscalerConfigDirty, false);
        m_cullInstancesDirty = std::exchange(other.m_cullInstancesDirty, true);
        m_maxTextureDimension = std::exchange(other.m_maxTextureDimension, 0u);
        m_textureVramBudgetBytes = std::exchange(other.m_textureVramBudgetBytes, 0ull);
        m_convertExrAcesCgToLinearSrgb = std::exchange(other.m_convertExrAcesCgToLinearSrgb, false);
        m_shaderHotReloadEnabled = std::exchange(other.m_shaderHotReloadEnabled, false);
        m_shaderWatchSeeded = std::exchange(other.m_shaderWatchSeeded, false);
        m_shaderWatchDir = std::move(other.m_shaderWatchDir);
        m_lastHotReloadPoll = std::exchange(other.m_lastHotReloadPoll, {});
        m_shaderWriteTimes = std::move(other.m_shaderWriteTimes);
        m_shaderReloadCount = std::exchange(other.m_shaderReloadCount, 0u);
        m_lastShaderReloadStatus = std::move(other.m_lastShaderReloadStatus);
        m_prevViewProj = std::exchange(other.m_prevViewProj, glm::mat4(1.0f));
        m_prevCameraPos = std::exchange(other.m_prevCameraPos, glm::vec3(0.0f));
        m_prevCameraForward = std::exchange(other.m_prevCameraForward, glm::vec3(0.0f, 0.0f, -1.0f));
        m_prevJitterUV = std::exchange(other.m_prevJitterUV, glm::vec2(0.0f));
        m_hasPrevViewProj = std::exchange(other.m_hasPrevViewProj, false);
        m_cameraFovY = std::exchange(other.m_cameraFovY, 45.0f);
        m_cameraNearClip = std::exchange(other.m_cameraNearClip, 0.05f);
        m_cameraFarClip = std::exchange(other.m_cameraFarClip, 500.0f);
        m_scene = std::exchange(other.m_scene, nullptr);
        m_camera = std::exchange(other.m_camera, nullptr);
        m_overlayRenderCallback = std::move(other.m_overlayRenderCallback);
        m_swapchainRecreatedCallback = std::move(other.m_swapchainRecreatedCallback);
        m_selection = std::move(other.m_selection);
        m_uploadedSelectionRevision = std::exchange(other.m_uploadedSelectionRevision, UINT64_MAX);
        m_uploadedMappingRevision = std::exchange(other.m_uploadedMappingRevision, UINT64_MAX);
        m_selectionMaskWords = std::move(other.m_selectionMaskWords);
        m_wireframeMeshSelectionState = std::move(other.m_wireframeMeshSelectionState);
        m_selectionHasAny = std::exchange(other.m_selectionHasAny, false);
        m_selectionOutlineEnabled = std::exchange(other.m_selectionOutlineEnabled, true);
        m_selectionMaskDirty = std::exchange(other.m_selectionMaskDirty, true);
        m_pickResultCallback = std::move(other.m_pickResultCallback);
        m_pendingPointPicks = std::move(other.m_pendingPointPicks);
        m_pendingMarqueePicks = std::move(other.m_pendingMarqueePicks);
        m_inFlightPicks = std::exchange(other.m_inFlightPicks, {});
        m_currentFrame = std::exchange(other.m_currentFrame, 0u);
        m_pendingWidth = std::exchange(other.m_pendingWidth, 0u);
        m_pendingHeight = std::exchange(other.m_pendingHeight, 0u);
        m_initialized = std::exchange(other.m_initialized, false);
        m_sceneDirty = std::exchange(other.m_sceneDirty, false);
        m_wireframeSceneDirty = std::exchange(other.m_wireframeSceneDirty, false);
        m_rtModeDirty = std::exchange(other.m_rtModeDirty, false);
        m_descriptorsDirty = std::exchange(other.m_descriptorsDirty, true);
        m_framebufferResized = std::exchange(other.m_framebufferResized, false);
        m_minimized = std::exchange(other.m_minimized, false);
        m_wireframeMode = std::exchange(other.m_wireframeMode, false);
        m_animationPlaying = std::exchange(other.m_animationPlaying, false);
    }
    return *this;
}

bool Renderer::initialize(VulkanContext& context) {
    if (m_initialized) {
        SPDLOG_WARN("Renderer: Already initialized");
        return true;
    }

    m_context = &context;

    VulkanSwapchain& swapchain = context.getSwapchain();
    m_renderPass = swapchain.getRenderPass();
    m_framebuffers = swapchain.getFramebuffers();
    if (!m_renderPass || m_framebuffers.empty()) {
        SPDLOG_ERROR("Renderer: Swapchain render pass or framebuffers not ready");
        m_context = nullptr;
        return false;
    }

    if (!createDescriptorResources(context)) {
        SPDLOG_ERROR("Renderer: Failed to create descriptor resources");
        m_initialized = true;
        cleanup(context);
        return false;
    }

    if (!createPipeline(context)) {
        SPDLOG_ERROR("Renderer: Failed to create graphics pipelines");
        m_initialized = true;
        cleanup(context);
        return false;
    }

    if (!createCommandBuffers(context)) {
        SPDLOG_ERROR("Renderer: Failed to create command buffers");
        m_initialized = true;
        cleanup(context);
        return false;
    }

    if (!createSyncObjects(context)) {
        SPDLOG_ERROR("Renderer: Failed to create synchronization objects");
        m_initialized = true;
        cleanup(context);
        return false;
    }

    m_sceneBridge = std::make_unique<usd_vk::SceneGpuBridge>();
    m_sceneBridge->setGpuSkinningEnabled(m_gpuSkinningEnabled);
    m_sceneBridge->setMaterialXLiveShadersEnabled(m_materialXLiveShadersEnabled);
    if (m_maxTextureDimension > 0u) {
        m_sceneBridge->getTextureManager().setMaxTextureDimension(m_maxTextureDimension);
    }
    if (m_textureVramBudgetBytes > 0ull) {
        m_sceneBridge->getTextureManager().setVramBudgetBytes(m_textureVramBudgetBytes);
    }
    m_sceneBridge->getTextureManager().setConvertExrAcesCgToLinearSrgb(m_convertExrAcesCgToLinearSrgb);
    if (!m_sceneBridge->initialize(context, !m_giSettings.forceDisableRT)) {
        SPDLOG_ERROR("Renderer: Failed to initialize SceneGpuBridge");
        m_initialized = true;
        cleanup(context);
        return false;
    }

    m_giPipeline = std::make_unique<usd_vk::LumenGIPipeline>();
    if (m_gpuCullingOverridden) {
        m_giPipeline->setGpuCullingEnabled(m_gpuCullingEnabled);
    } else {
        m_gpuCullingEnabled = context.supportsDrawIndirectCount() && context.supportsDrawIndirectFirstInstance();
    }
    m_giPipeline->setVolumetricsEnabled(m_volumetricsEnabled);
    m_giPipeline->setMultithreadedRecording(m_multithreadedRecording);
    m_giPipeline->setUpscalerConfig(context, m_upscalerConfig);

    if (!m_giPipeline->initialize(context, m_renderPass, swapchain.getExtent())) {
        SPDLOG_ERROR("Renderer: Failed to initialize LumenGIPipeline");
        m_initialized = true;
        cleanup(context);
        return false;
    }
    m_giPipeline->setSelectionOutlineEnabled(m_selectionOutlineEnabled);
    m_giPipeline->setAnimationPlaying(m_animationPlaying);

    m_gpuProfiler = std::make_unique<usd_vk::GpuProfiler>();
    if (!m_gpuProfiler->initialize(context, MAX_FRAMES_IN_FLIGHT, 64u, /*useComputeQueue=*/false)) {
        SPDLOG_WARN("Renderer: GpuProfiler initialization failed; GPU timestamps disabled");
        m_gpuProfiler.reset();
    } else {
        m_gpuProfiler->setRequireExplicitSubmit(true);
    }
    m_profilerSlotRecorded.fill(false);

    if (context.supportsTimelineSemaphore()) {
        m_asyncCompute = std::make_unique<usd_vk::AsyncComputeSync>();
        if (!m_asyncCompute->initialize(context, MAX_FRAMES_IN_FLIGHT)) {
            SPDLOG_WARN("Renderer: AsyncComputeSync initialization failed; async compute disabled");
            m_asyncCompute.reset();
            m_asyncComputeEnabled = false;
        }
    } else {
        m_asyncComputeEnabled = false;
    }
    m_lastGraphicsTimelineVal = 0ull;

    m_giPipeline->updateSceneDescriptors(context, *m_sceneBridge);
    m_descriptorsDirty = false;
    m_cullInstancesDirty = true;
    m_upscalerConfigDirty = false;
    m_rtModeDirty = false;
    m_hasPrevViewProj = false;

    m_initialized = true;
    if (m_scene != nullptr) {
        m_sceneDirty = true;
        m_wireframeSceneDirty = true;
    }

    SPDLOG_INFO("Renderer: Initialized ({} frames in flight, {} swapchain images, RT={}, AsyncCompute={}, GpuCull={})",
                MAX_FRAMES_IN_FLIGHT, swapchain.getImageCount(), isRayTracingActive() ? "active" : "fallback",
                isUsingDedicatedComputeQueue() ? "dedicated" : "shared", isGpuCullingEnabled() ? "ON" : "OFF");
    return true;
}

void Renderer::setScene(const Scene* scene) {
    m_scene = scene;
    m_sceneDirty = true;
    m_wireframeSceneDirty = true;
    m_cullInstancesDirty = true;
    m_hasPrevViewProj = false;
    m_selectionMaskDirty = true;
    m_uploadedSelectionRevision = UINT64_MAX;
    m_uploadedMappingRevision = UINT64_MAX;
    m_pendingPointPicks.clear();
    m_pendingMarqueePicks.clear();
    m_inFlightPicks.fill(InFlightPickSlot{});
    if (m_sceneBridge) {
        m_sceneBridge->invalidate();
    }
    if (m_giPipeline) {
        m_giPipeline->resetTemporalHistory();
        m_giPipeline->requestClearSurfaceCache();
    }
}

void Renderer::setCamera(Camera* camera) {
    m_camera = camera;
    m_hasPrevViewProj = false;
    if (m_giPipeline) {
        m_giPipeline->resetTemporalHistory();
    }
}

void Renderer::setOverlayRenderCallback(OverlayRenderCallback callback) {
    m_overlayRenderCallback = std::move(callback);
}

void Renderer::setSwapchainRecreatedCallback(SwapchainRecreatedCallback callback) {
    m_swapchainRecreatedCallback = std::move(callback);
}

void Renderer::setSelection(const SelectionSet& selection) {
    if (m_selection == selection) {
        return;
    }
    m_selection = selection;
    m_selectionMaskDirty = true;
}

void Renderer::setSelectionOutlineEnabled(bool enabled) {
    m_selectionOutlineEnabled = enabled;
    if (m_giPipeline) {
        m_giPipeline->setSelectionOutlineEnabled(enabled);
    }
}

void Renderer::setPickResultCallback(PickResultCallback callback) {
    m_pickResultCallback = std::move(callback);
}

void Renderer::requestPointPick(const GpuPickRequest& request) {
    m_pendingPointPicks.push_back(request);
}

void Renderer::requestMarqueePick(const GpuMarqueeRequest& request) {
    m_pendingMarqueePicks.push_back(request);
}

void Renderer::syncSelectionMask(VulkanContext& context) {
    const uint64_t selRev = m_selection.revision();
    const uint64_t mapRev = m_sceneBridge ? m_sceneBridge->getInstanceMappingRevision() : 0u;
    if (!m_selectionMaskDirty && selRev == m_uploadedSelectionRevision && mapRev == m_uploadedMappingRevision) {
        return;
    }

    if (m_scene && m_sceneBridge) {
        m_sceneBridge->buildSelectionMaskWords(*m_scene, m_selection, m_selectionMaskWords, m_selectionHasAny);
        if (m_giPipeline && m_giPipeline->isInitialized()) {
            m_giPipeline->updateSelectionMask(context, m_selectionMaskWords, m_sceneBridge->getInstanceCount(),
                                              m_selectionHasAny);
        }
    } else {
        m_selectionMaskWords.assign(1u, 0u);
        m_selectionHasAny = false;
        if (m_giPipeline && m_giPipeline->isInitialized()) {
            m_giPipeline->updateSelectionMask(context, m_selectionMaskWords, 0u, false);
        }
    }

    // Build per-mesh selection state for Wireframe legacy pipeline highlighting
    m_wireframeMeshSelectionState.clear();
    if (m_scene && !m_selection.empty() && !m_scene->getMeshes().empty()) {
        m_wireframeMeshSelectionState.assign(m_scene->getMeshes().size(), 0u);
        for (const auto& inst : m_scene->getInstances()) {
            if (!inst.visible || inst.meshIndex >= m_wireframeMeshSelectionState.size()) {
                continue;
            }
            const uint8_t state = evalWireframeInstanceSelection(inst, m_selection);
            if (state > m_wireframeMeshSelectionState[inst.meshIndex]) {
                m_wireframeMeshSelectionState[inst.meshIndex] = state;
            }
        }
    }

    m_uploadedSelectionRevision = selRev;
    m_uploadedMappingRevision = mapRev;
    m_selectionMaskDirty = false;
}

void Renderer::computeUnjitteredCameraRay(vk::Extent2D displayExtent, float normU, float normV, glm::vec3& outOrigin,
                                          glm::vec3& outDir, float& outTMin, float& outTMax) const {
    const float dw = static_cast<float>(std::max(1u, displayExtent.width));
    const float dh = static_cast<float>(std::max(1u, displayExtent.height));
    const float aspect = dw / dh;

    glm::mat4 view{1.0f};
    glm::mat4 proj{1.0f};
    glm::vec3 camPos{2.0f, 2.0f, 2.0f};
    if (m_camera) {
        view = m_camera->getViewMatrix();
        proj = m_camera->getProjectionMatrix(aspect, m_cameraFovY, m_cameraNearClip, m_cameraFarClip);
        camPos = m_camera->getPosition();
    } else {
        view = glm::lookAt(camPos, glm::vec3(0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        proj = glm::perspectiveRH_ZO(glm::radians(m_cameraFovY), aspect, m_cameraNearClip, m_cameraFarClip);
        proj[1][1] *= -1.0f;
    }

    const float u = std::clamp(std::isfinite(normU) ? normU : 0.5f, 0.0f, 1.0f);
    const float v = std::clamp(std::isfinite(normV) ? normV : 0.5f, 0.0f, 1.0f);
    const float ndcX = u * 2.0f - 1.0f;
    const float ndcY = v * 2.0f - 1.0f;

    const glm::mat4 invVP = glm::inverse(proj * view);
    glm::vec4 nearH = invVP * glm::vec4(ndcX, ndcY, 0.0f, 1.0f);
    glm::vec4 farH = invVP * glm::vec4(ndcX, ndcY, 1.0f, 1.0f);
    const glm::vec3 nearW = (std::abs(nearH.w) > 1e-6f) ? (glm::vec3(nearH) / nearH.w) : camPos;
    const glm::vec3 farW =
        (std::abs(farH.w) > 1e-6f) ? (glm::vec3(farH) / farH.w) : (camPos + glm::vec3(0.0f, 0.0f, -1.0f));

    const glm::vec3 span = farW - nearW;
    const float spanLen = glm::length(span);
    outOrigin = nearW;
    outDir = (spanLen > 1e-6f) ? (span / spanLen) : glm::vec3(0.0f, 0.0f, -1.0f);
    outTMin = 1e-4f;
    outTMax = std::max(spanLen, m_cameraFarClip);
}

GpuPickResult Renderer::pickPointCPU(vk::Extent2D displayExtent, float normU, float normV, SelectionOp op,
                                     bool skipTransparentGlass, const std::vector<uint32_t>& excludeSceneInstances,
                                     uint64_t userTag) const {
    GpuPickResult res{};
    res.isMarquee = false;
    res.op = op;
    res.userTag = userTag;

    if (!m_scene || !m_scene->isLoaded()) {
        return res;
    }

    glm::vec3 origin{0.0f};
    glm::vec3 dir{0.0f, 0.0f, -1.0f};
    float tMin = 1e-4f;
    float tMax = m_cameraFarClip;
    computeUnjitteredCameraRay(displayExtent, normU, normV, origin, dir, tMin, tMax);

    RaycastPickFilter filter{};
    filter.skipTransparentGlass = skipTransparentGlass;
    filter.excludeSceneInstances = excludeSceneInstances;

    if (const auto hit = m_scene->raycastPickCPU(origin, dir, filter); hit.has_value()) {
        res.hit = true;
        res.sceneInstanceIndex = hit->sceneInstanceIndex;
        res.triangleIndex = hit->triangleIndex;
    }
    return res;
}

GpuPickResult Renderer::pickMarqueeCPU(vk::Extent2D displayExtent, float normU0, float normV0, float normU1,
                                       float normV1, SelectionOp op, uint64_t userTag) const {
    GpuPickResult res{};
    res.isMarquee = true;
    res.op = op;
    res.userTag = userTag;

    if (!m_scene || !m_scene->isLoaded()) {
        return res;
    }
    if (!std::isfinite(normU0) || !std::isfinite(normV0) || !std::isfinite(normU1) || !std::isfinite(normV1)) {
        return res;
    }

    const float uMin = std::min(normU0, normU1);
    const float uMax = std::max(normU0, normU1);
    const float vMin = std::min(normV0, normV1);
    const float vMax = std::max(normV0, normV1);
    if (uMax < 0.0f || uMin > 1.0f || vMax < 0.0f || vMin > 1.0f) {
        return res;
    }

    const float dw = static_cast<float>(std::max(1u, displayExtent.width));
    const float dh = static_cast<float>(std::max(1u, displayExtent.height));
    const float aspect = dw / dh;

    glm::mat4 view{1.0f};
    glm::mat4 proj{1.0f};
    if (m_camera) {
        view = m_camera->getViewMatrix();
        proj = m_camera->getProjectionMatrix(aspect, m_cameraFovY, m_cameraNearClip, m_cameraFarClip);
    } else {
        view = glm::lookAt(glm::vec3(2.0f, 2.0f, 2.0f), glm::vec3(0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        proj = glm::perspectiveRH_ZO(glm::radians(m_cameraFovY), aspect, m_cameraNearClip, m_cameraFarClip);
        proj[1][1] *= -1.0f;
    }
    const glm::mat4 vp = proj * view;

    const auto& instances = m_scene->getInstances();
    const auto& prototypes = m_scene->getPrototypes();
    for (size_t i = 0; i < instances.size(); ++i) {
        const SceneInstance& inst = instances[i];
        if (!inst.visible || !inst.worldBounds.isValid()) {
            continue;
        }
        const glm::vec3 bMin = inst.worldBounds.getMin();
        const glm::vec3 bMax = inst.worldBounds.getMax();

        float minU = 1e9f, maxU = -1e9f;
        float minV = 1e9f, maxV = -1e9f;
        uint32_t frontCount = 0u;
        uint32_t behindCount = 0u;

        for (int c = 0; c < 8; ++c) {
            const glm::vec3 corner((c & 1) ? bMax.x : bMin.x, (c & 2) ? bMax.y : bMin.y, (c & 4) ? bMax.z : bMin.z);
            const glm::vec4 clip = vp * glm::vec4(corner, 1.0f);
            if (clip.w > 1e-5f) {
                const float invW = 1.0f / clip.w;
                const float u = (clip.x * invW) * 0.5f + 0.5f;
                const float v = (clip.y * invW) * 0.5f + 0.5f;
                minU = std::min(minU, u);
                maxU = std::max(maxU, u);
                minV = std::min(minV, v);
                maxV = std::max(maxV, v);
                ++frontCount;
            } else {
                ++behindCount;
            }
        }
        if (frontCount == 0u) {
            continue;
        }
        if (behindCount > 0u) {
            minU = 0.0f;
            maxU = 1.0f;
            minV = 0.0f;
            maxV = 1.0f;
        }

        if (maxU < uMin || minU > uMax || maxV < vMin || minV > vMax) {
            continue;
        }

        const bool aabbInsideMarquee = (minU >= uMin && maxU <= uMax && minV >= vMin && maxV <= vMax);
        const bool hasPrototype = (inst.prototypeId >= 0 && static_cast<size_t>(inst.prototypeId) < prototypes.size());

        bool matched = false;
        if (aabbInsideMarquee || !hasPrototype) {
            // Fast-path accept when the projected AABB is fully inside the marquee, or
            // conservative AABB-overlap fallback when no prototype vertices are available.
            matched = true;
        } else {
            const auto& verts = prototypes[static_cast<size_t>(inst.prototypeId)].getVertices();
            const size_t stride = std::max<size_t>(1u, verts.size() / 256u);
            const glm::mat4 mvp = vp * inst.transform;
            for (size_t vi = 0; vi < verts.size(); vi += stride) {
                const glm::vec4 clip = mvp * glm::vec4(verts[vi], 1.0f);
                if (clip.w > 1e-5f && clip.z >= 0.0f && clip.z <= clip.w) {
                    const float u = (clip.x / clip.w) * 0.5f + 0.5f;
                    const float v = (clip.y / clip.w) * 0.5f + 0.5f;
                    if (u >= uMin && u <= uMax && v >= vMin && v <= vMax) {
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched && uMin >= minU && uMax <= maxU && vMin >= minV && vMax <= maxV) {
                const float midU = 0.5f * (uMin + uMax);
                const float midV = 0.5f * (vMin + vMax);
                const GpuPickResult centerHit = pickPointCPU(displayExtent, midU, midV, op, false, {}, userTag);
                if (centerHit.hit && centerHit.sceneInstanceIndex == static_cast<uint32_t>(i)) {
                    matched = true;
                }
            }
        }

        if (matched) {
            res.marqueeSceneInstances.push_back(static_cast<uint32_t>(i));
        }
    }

    res.hit = !res.marqueeSceneInstances.empty();
    return res;
}

void Renderer::collectCompletedPickSlot(VulkanContext& context, uint32_t slot) {
    if (slot >= MAX_FRAMES_IN_FLIGHT) {
        return;
    }
    InFlightPickSlot& pending = m_inFlightPicks[slot];
    if (pending.kind == InFlightPickKind::None) {
        return;
    }

    const InFlightPickSlot info = pending;
    pending = InFlightPickSlot{};

    if (!m_giPipeline || !m_sceneBridge) {
        return;
    }

    GpuPickResult result{};
    result.op = info.op;
    result.userTag = info.userTag;
    result.isMarquee = (info.kind == InFlightPickKind::Marquee);

    const bool mappingFresh = (info.mappingRevision == m_sceneBridge->getInstanceMappingRevision());
    if (mappingFresh) {
        if (info.kind == InFlightPickKind::PointGBuffer) {
            uint32_t gpuInstPlusOne = 0u;
            uint32_t triIdx = 0u;
            if (m_giPipeline->collectPointPickResult(context, slot, gpuInstPlusOne, triIdx) && gpuInstPlusOne > 0u) {
                if (const auto sceneIdx = m_sceneBridge->mapGpuInstanceToSceneIndex(gpuInstPlusOne - 1u)) {
                    result.hit = true;
                    result.sceneInstanceIndex = *sceneIdx;
                    result.triangleIndex = triIdx;
                }
            }
        } else if (info.kind == InFlightPickKind::PointRay) {
            uint32_t gpuInstPlusOne = 0u;
            uint32_t triIdx = 0u;
            float hitT = 0.0f;
            if (m_giPipeline->collectRayPickResult(context, slot, gpuInstPlusOne, triIdx, hitT) &&
                gpuInstPlusOne > 0u) {
                if (const auto sceneIdx = m_sceneBridge->mapGpuInstanceToSceneIndex(gpuInstPlusOne - 1u)) {
                    result.hit = true;
                    result.sceneInstanceIndex = *sceneIdx;
                    result.triangleIndex = triIdx;
                }
            }
        } else if (info.kind == InFlightPickKind::Marquee) {
            std::vector<uint32_t> gpuIds;
            m_giPipeline->collectMarqueePickResult(context, slot, info.instanceCount, info.wordCount, gpuIds);
            result.marqueeSceneInstances.reserve(gpuIds.size());
            for (uint32_t gpuId : gpuIds) {
                if (const auto sceneIdx = m_sceneBridge->mapGpuInstanceToSceneIndex(gpuId)) {
                    result.marqueeSceneInstances.push_back(*sceneIdx);
                }
            }
            std::sort(result.marqueeSceneInstances.begin(), result.marqueeSceneInstances.end());
            result.marqueeSceneInstances.erase(
                std::unique(result.marqueeSceneInstances.begin(), result.marqueeSceneInstances.end()),
                result.marqueeSceneInstances.end());
            result.hit = !result.marqueeSceneInstances.empty();
        }
    }

    if (m_pickResultCallback) {
        m_pickResultCallback(result);
    }
}

GpuPickResult Renderer::pickAtNormalizedSync(VulkanContext& context, float normU, float normV, bool forceRaycast,
                                             bool skipTransparentGlass,
                                             const std::vector<uint32_t>& excludeSceneInstances) {
    GpuPickResult res{};
    res.isMarquee = false;
    res.op = SelectionOp::Replace;
    if (!m_initialized || !m_scene || !m_scene->isLoaded()) {
        return res;
    }

    const bool useGBuffer = !m_wireframeMode && !forceRaycast && !skipTransparentGlass &&
                            excludeSceneInstances.empty() && m_giPipeline && m_giPipeline->hasValidCaptureFrame() &&
                            m_sceneBridge && m_sceneBridge->getInstanceCount() > 0u;

    if (useGBuffer) {
        uint32_t gpuInstPlusOne = 0u;
        uint32_t triIdx = 0u;
        if (m_giPipeline->readPointPickSync(context, normU, normV, gpuInstPlusOne, triIdx) && gpuInstPlusOne > 0u) {
            if (const auto sceneIdx = m_sceneBridge->mapGpuInstanceToSceneIndex(gpuInstPlusOne - 1u)) {
                res.hit = true;
                res.sceneInstanceIndex = *sceneIdx;
                res.triangleIndex = triIdx;
            }
        }
        return res;
    }

    const vk::Extent2D extent = context.getSwapchain().getExtent();

    if (m_giPipeline && m_sceneBridge &&
        m_giPipeline->canDispatchRayPick(*m_sceneBridge, m_giSettings.forceDisableRT)) {
        std::vector<uint32_t> excludeGpuIds;
        excludeGpuIds.reserve(excludeSceneInstances.size());
        for (uint32_t sceneIdx : excludeSceneInstances) {
            if (const auto gpuId = m_sceneBridge->mapSceneIndexToGpuInstance(sceneIdx)) {
                excludeGpuIds.push_back(*gpuId);
            }
        }
        if (excludeGpuIds.size() <= 16u) {
            glm::vec3 origin{0.0f};
            glm::vec3 dir{0.0f, 0.0f, -1.0f};
            float tMin = 1e-4f;
            float tMax = m_cameraFarClip;
            computeUnjitteredCameraRay(extent, normU, normV, origin, dir, tMin, tMax);

            uint32_t gpuInstPlusOne = 0u;
            uint32_t triIdx = 0u;
            float hitT = 0.0f;
            if (m_giPipeline->executeRayPickSync(context, origin, dir, tMin, tMax, skipTransparentGlass, excludeGpuIds,
                                                 m_sceneBridge->getInstanceCount(), m_sceneBridge->getMaterialCount(),
                                                 gpuInstPlusOne, triIdx, hitT)) {
                if (gpuInstPlusOne > 0u) {
                    if (const auto sceneIdx = m_sceneBridge->mapGpuInstanceToSceneIndex(gpuInstPlusOne - 1u)) {
                        res.hit = true;
                        res.sceneInstanceIndex = *sceneIdx;
                        res.triangleIndex = triIdx;
                    }
                }
                return res;
            }
        }
    }

    return pickPointCPU(extent, normU, normV, SelectionOp::Replace, skipTransparentGlass, excludeSceneInstances, 0u);
}

GpuPickResult Renderer::pickMarqueeNormalizedSync(VulkanContext& context, float normU0, float normV0, float normU1,
                                                  float normV1) {
    GpuPickResult res{};
    res.isMarquee = true;
    res.op = SelectionOp::Replace;
    if (!m_initialized || !m_scene || !m_scene->isLoaded()) {
        return res;
    }

    if (!m_wireframeMode && m_giPipeline && m_giPipeline->hasValidCaptureFrame() && m_sceneBridge &&
        m_sceneBridge->getInstanceCount() > 0u) {
        std::vector<uint32_t> gpuIds;
        if (m_giPipeline->executeMarqueePickSync(context, normU0, normV0, normU1, normV1,
                                                 m_sceneBridge->getInstanceCount(), gpuIds)) {
            res.marqueeSceneInstances.reserve(gpuIds.size());
            for (uint32_t gpuId : gpuIds) {
                if (const auto sceneIdx = m_sceneBridge->mapGpuInstanceToSceneIndex(gpuId)) {
                    res.marqueeSceneInstances.push_back(*sceneIdx);
                }
            }
            std::sort(res.marqueeSceneInstances.begin(), res.marqueeSceneInstances.end());
            res.marqueeSceneInstances.erase(
                std::unique(res.marqueeSceneInstances.begin(), res.marqueeSceneInstances.end()),
                res.marqueeSceneInstances.end());
            res.hit = !res.marqueeSceneInstances.empty();
            return res;
        }
        return res;
    }

    return pickMarqueeCPU(context.getSwapchain().getExtent(), normU0, normV0, normU1, normV1, SelectionOp::Replace, 0u);
}

void Renderer::setWireframeMode(bool enabled) {
    m_wireframeMode = enabled;
    if (enabled) {
        if (m_giSettings.renderMode != usd_vk::RenderMode::Wireframe) {
            m_prevNonWireframeMode = m_giSettings.renderMode;
        }
        m_giSettings.renderMode = usd_vk::RenderMode::Wireframe;
    } else if (m_giSettings.renderMode == usd_vk::RenderMode::Wireframe) {
        m_giSettings.renderMode = m_prevNonWireframeMode;
        resetTemporalHistory();
    }
}

void Renderer::setGISettings(const usd_vk::LumenGISettings& settings) {
    const bool rtToggleChanged = (m_giSettings.forceDisableRT != settings.forceDisableRT);
    const bool modeChanged =
        (m_giSettings.renderMode != settings.renderMode) || (m_giSettings.enableSSGI != settings.enableSSGI) ||
        (m_giSettings.enableSurfaceCache != settings.enableSurfaceCache) ||
        (m_giSettings.enableDenoise != settings.enableDenoise) ||
        (m_giSettings.rtMaxBounces != settings.rtMaxBounces) || (m_giSettings.rtAoSamples != settings.rtAoSamples) ||
        (m_giSettings.ptMaxBounces != settings.ptMaxBounces) ||
        (m_giSettings.ptEnableRussianRoulette != settings.ptEnableRussianRoulette) ||
        (m_giSettings.ptUseHardwareSER != settings.ptUseHardwareSER) ||
        (m_giSettings.ptDenoiserMode != settings.ptDenoiserMode) ||
        (std::abs(m_giSettings.ptFireflyClamp - settings.ptFireflyClamp) > 1e-6f);

    m_giSettings = settings;
    if (settings.renderMode != usd_vk::RenderMode::Wireframe) {
        m_prevNonWireframeMode = settings.renderMode;
    }
    m_wireframeMode = (settings.renderMode == usd_vk::RenderMode::Wireframe);

    if (rtToggleChanged) {
        m_rtModeDirty = true;
    }
    if (rtToggleChanged || modeChanged) {
        resetTemporalHistory();
    }
}

void Renderer::setRenderMode(usd_vk::RenderMode mode) {
    const bool changed = (m_giSettings.renderMode != mode);
    m_giSettings.renderMode = mode;
    if (mode != usd_vk::RenderMode::Wireframe) {
        m_prevNonWireframeMode = mode;
    }
    m_wireframeMode = (mode == usd_vk::RenderMode::Wireframe);
    if (changed) {
        resetTemporalHistory();
    }
}

void Renderer::setDebugView(usd_vk::DebugView view) {
    m_giSettings.debugView = view;
}

void Renderer::setTonemapMode(usd_vk::TonemapMode mode) {
    m_giSettings.tonemapMode = mode;
}

void Renderer::setForceDisableRT(bool disable) {
    if (m_giSettings.forceDisableRT != disable) {
        m_giSettings.forceDisableRT = disable;
        m_rtModeDirty = true;
        resetTemporalHistory();
    }
}

bool Renderer::isRayTracingActive() const {
    return m_sceneBridge && m_sceneBridge->isRayTracingActive() && !m_giSettings.forceDisableRT;
}

void Renderer::setGpuSkinningEnabled(bool enabled) {
    m_gpuSkinningEnabled = enabled;
    if (m_sceneBridge) {
        m_sceneBridge->setGpuSkinningEnabled(enabled);
    }
}

void Renderer::setGpuCullingEnabled(bool enabled) {
    m_gpuCullingOverridden = true;
    m_gpuCullingEnabled = enabled;
    if (m_giPipeline) {
        m_giPipeline->setGpuCullingEnabled(enabled);
    }
}

bool Renderer::isGpuCullingEnabled() const {
    return m_giPipeline ? m_giPipeline->isGpuCullingEnabled() : m_gpuCullingEnabled;
}

GpuCullStats Renderer::getGpuCullStats() const {
    return m_giPipeline ? m_giPipeline->getGpuCullStats() : GpuCullStats{};
}

void Renderer::setMaterialXLiveShadersEnabled(bool enabled) {
    m_materialXLiveShadersEnabled = enabled;
    if (m_sceneBridge) {
        m_sceneBridge->setMaterialXLiveShadersEnabled(enabled);
    }
    m_cullInstancesDirty = true;
}

void Renderer::setVolumetricsEnabled(bool enabled) {
    m_volumetricsEnabled = enabled;
    if (m_giPipeline) {
        m_giPipeline->setVolumetricsEnabled(enabled);
    }
}

uint32_t Renderer::getVolumeCount() const {
    return m_sceneBridge ? m_sceneBridge->getVolumeCount() : 0u;
}

void Renderer::setUpscalerConfig(const UpscalerConfig& config) {
    UpscalerConfig clamped = config;
    clamped.renderScale = std::clamp(clamped.renderScale, 0.5f, 1.0f);
    clamped.sharpness = std::clamp(clamped.sharpness, 0.0f, 1.0f);
    m_upscalerConfig = clamped;
    m_upscalerConfigDirty = true;
}

bool Renderer::isUpscalerActive() const {
    return m_giPipeline ? m_giPipeline->isUpscalerActive() : (m_upscalerConfig.backend != UpscalerBackend::None);
}

UpscalerBackend Renderer::getActiveUpscalerBackend() const {
    return m_giPipeline ? m_giPipeline->getActiveUpscalerBackend()
                        : TemporalUpscaler::resolveEffectiveBackend(m_upscalerConfig.backend);
}

vk::Extent2D Renderer::getInternalRenderExtent() const {
    return m_giPipeline ? m_giPipeline->getRenderExtent() : vk::Extent2D{0u, 0u};
}

void Renderer::setMultithreadedRecording(bool enabled) {
    m_multithreadedRecording = enabled;
    if (m_giPipeline) {
        m_giPipeline->setMultithreadedRecording(enabled);
    }
}

uint32_t Renderer::getRecorderWorkerCount() const {
    return m_giPipeline ? m_giPipeline->getRecorderWorkerCount() : 0u;
}

void Renderer::setAsyncComputeEnabled(bool enabled) {
    m_asyncComputeEnabled = enabled;
}

bool Renderer::isUsingDedicatedComputeQueue() const {
    return m_asyncCompute && m_asyncCompute->isUsingDedicatedComputeQueue();
}

const std::vector<GpuPassTiming>& Renderer::getGpuPassTimings() const {
    static const std::vector<GpuPassTiming> kEmpty;
    return m_gpuProfiler ? m_gpuProfiler->getLastResults() : kEmpty;
}

double Renderer::getTotalGpuMs() const {
    return m_gpuProfiler ? m_gpuProfiler->getTotalGpuMs() : 0.0;
}

bool Renderer::isGpuProfilerSupported() const {
    return m_gpuProfiler && m_gpuProfiler->isSupported();
}

TextureResidencyStats Renderer::getTextureResidencyStats() const {
    if (m_sceneBridge) {
        return m_sceneBridge->getTextureManager().getResidencyStats();
    }
    return TextureResidencyStats{};
}

void Renderer::setMaxTextureDimension(uint32_t maxDim) {
    m_maxTextureDimension = maxDim;
    if (m_sceneBridge && maxDim > 0u) {
        m_sceneBridge->getTextureManager().setMaxTextureDimension(maxDim);
    }
}

void Renderer::setTextureVramBudgetBytes(uint64_t bytes) {
    m_textureVramBudgetBytes = bytes;
    if (m_sceneBridge && bytes > 0ull) {
        m_sceneBridge->getTextureManager().setVramBudgetBytes(bytes);
    }
}

void Renderer::setConvertExrAcesCgToLinearSrgb(bool enabled) {
    m_convertExrAcesCgToLinearSrgb = enabled;
    if (m_sceneBridge) {
        m_sceneBridge->getTextureManager().setConvertExrAcesCgToLinearSrgb(enabled);
    }
}

std::filesystem::path Renderer::discoverShaderWatchDir() const {
    namespace fs = std::filesystem;
    std::error_code ec;

    std::vector<fs::path> roots;
    if (fs::path cwd = fs::current_path(ec); !ec) {
        roots.push_back(cwd);
        roots.push_back(cwd.parent_path());
        roots.push_back(cwd.parent_path().parent_path());
    }
    if (fs::path exe = getExecutablePath(); !exe.empty()) {
        fs::path d = exe.parent_path();
        for (int i = 0; i < 6 && !d.empty(); ++i) {
            roots.push_back(d);
            if (d == d.parent_path())
                break;
            d = d.parent_path();
        }
    }

    for (const auto& root : roots) {
        fs::path cand = root / "src" / "shaders";
        if (fs::exists(cand / "gbuffer.vert", ec) && !ec) {
            return fs::weakly_canonical(cand, ec);
        }
    }
    return {};
}

void Renderer::setShaderHotReloadEnabled(bool enabled) {
    if (m_shaderHotReloadEnabled == enabled) {
        return;
    }
    m_shaderHotReloadEnabled = enabled;
    if (enabled) {
        m_shaderWatchSeeded = false;
        m_shaderWriteTimes.clear();
        m_lastHotReloadPoll = {};
        m_lastShaderReloadStatus = "Watching shaders";
    } else {
        m_lastShaderReloadStatus = "Disabled";
    }
}

void Renderer::setShaderWatchDirectory(const std::filesystem::path& dir) {
    m_shaderWatchDir = dir;
    m_shaderWatchSeeded = false;
    m_shaderWriteTimes.clear();
    m_lastHotReloadPoll = {};
}

bool Renderer::pollShaderHotReload(VulkanContext& context, bool forceImmediate) {
    if (!m_initialized || (!m_shaderHotReloadEnabled && !forceImmediate)) {
        return false;
    }

    const auto now = std::chrono::steady_clock::now();
    if (!forceImmediate && m_shaderWatchSeeded && (now - m_lastHotReloadPoll) < std::chrono::milliseconds(250)) {
        return false;
    }
    m_lastHotReloadPoll = now;

    if (m_shaderWatchDir.empty()) {
        m_shaderWatchDir = discoverShaderWatchDir();
        if (m_shaderWatchDir.empty()) {
            m_lastShaderReloadStatus = "src/shaders not found";
            return false;
        }
    }

    namespace fs = std::filesystem;
    std::error_code ec;
    std::vector<fs::path> changedFiles;

    for (const auto& entry : fs::recursive_directory_iterator(m_shaderWatchDir, ec)) {
        if (ec)
            break;
        if (!entry.is_regular_file(ec) || ec)
            continue;
        const fs::path& p = entry.path();
        if (!isWatchedShaderExtension(p))
            continue;

        const auto wt = fs::last_write_time(p, ec);
        if (ec)
            continue;

        const std::string key = p.string();
        auto it = m_shaderWriteTimes.find(key);
        if (it == m_shaderWriteTimes.end()) {
            m_shaderWriteTimes.emplace(key, wt);
            if (m_shaderWatchSeeded) {
                changedFiles.push_back(p);
            }
        } else if (it->second != wt) {
            it->second = wt;
            changedFiles.push_back(p);
        }
    }

    if (!m_shaderWatchSeeded) {
        m_shaderWatchSeeded = true;
        if (!forceImmediate) {
            return false;
        }
    }

    if (changedFiles.empty() && !forceImmediate) {
        return false;
    }

    SPDLOG_INFO("Renderer: Shader hot-reload triggered ({} modified file(s))", changedFiles.size());

    bool reloadedAny = false;
    if (m_giPipeline && m_giPipeline->isInitialized()) {
        std::string errMsg;
        if (!m_giPipeline->reloadShadersFromSource(context, m_shaderWatchDir, errMsg)) {
            SPDLOG_ERROR("Renderer: Shader hot-reload failed (keeping previous working pipelines): {}", errMsg);
            m_lastShaderReloadStatus = "Error: " + errMsg;
            return false;
        }
        reloadedAny = true;
    }

    // Also reload legacy wireframe shaders if present
    bool legacyChanged = false;
    if (m_vertexShader && m_vertexShader->checkForReload(context)) {
        legacyChanged = true;
    }
    if (m_fragmentShader && m_fragmentShader->checkForReload(context)) {
        legacyChanged = true;
    }
    if (legacyChanged) {
        context.waitIdle();
        const vk::Extent2D ext = context.getSwapchain().getExtent();
        m_fillPipelineConfig.renderPass = m_renderPass;
        m_fillPipelineConfig.extent = ext;
        if (m_pipeline && !m_pipeline->rebuildGraphicsPipeline(context, m_fillPipelineConfig)) {
            SPDLOG_WARN("Renderer: Failed to rebuild fill pipeline after shader hot-reload");
        }
        if (m_wireframePipeline) {
            m_wireframePipelineConfig.renderPass = m_renderPass;
            m_wireframePipelineConfig.extent = ext;
            if (!m_wireframePipeline->rebuildGraphicsPipeline(context, m_wireframePipelineConfig)) {
                SPDLOG_WARN("Renderer: Failed to rebuild wireframe pipeline after shader hot-reload");
            }
        }
        reloadedAny = true;
    }

    if (reloadedAny) {
        ++m_shaderReloadCount;
        m_lastShaderReloadStatus = "Reloaded OK (#" + std::to_string(m_shaderReloadCount) + ")";
        SPDLOG_INFO("Renderer: Shader hot-reload complete (#{})", m_shaderReloadCount);
    }
    return reloadedAny;
}

usd_vk::LumenGIStats Renderer::getGIStats() const {
    usd_vk::LumenGIStats stats{};
    if (m_sceneBridge) {
        stats.prototypeCount = m_sceneBridge->getPrototypeCount();
        stats.instanceCount = m_sceneBridge->getInstanceCount();
        stats.materialCount = m_sceneBridge->getMaterialCount();
        stats.proceduralMaterialCount = m_sceneBridge->getProceduralMaterialCount();
        stats.textureCount = static_cast<uint32_t>(m_sceneBridge->getTextureManager().getTextureCount());
        stats.udimSetCount = m_sceneBridge->getUdimSetCount();
        stats.udimTileCount = m_sceneBridge->getUdimTileCount();
        stats.lightCount = m_sceneBridge->getLightCount();
        stats.blasCount = m_sceneBridge->getAccelStructures().getBLASCount();
        stats.triangleCount = m_sceneBridge->getTotalTriangleCount();
        stats.prototypeTriangleCount = m_sceneBridge->getPrototypeTriangleCount();
        stats.geometryVramBytes = m_sceneBridge->getGeometryVramBytes();
        stats.accelStructVramBytes = m_sceneBridge->getAccelStructures().getTotalAccelStructureBytes();
        stats.blasUncompactedBytes = m_sceneBridge->getAccelStructures().getBlasUncompactedBytes();
        stats.blasCompactedBytes = m_sceneBridge->getAccelStructures().getBlasCompactedBytes();
        stats.compactedBlasCount = m_sceneBridge->getAccelStructures().getCompactedBlasCount();
        stats.tlasAllocationCount = m_sceneBridge->getAccelStructures().getTlasAllocationCount();
        stats.tlasInPlaceRebuildCount = m_sceneBridge->getAccelStructures().getTlasInPlaceRebuildCount();
        stats.blasRefitCount = m_sceneBridge->getAccelStructures().getBlasRefitCount();
        stats.blasPeriodicRebuildCount = m_sceneBridge->getAccelStructures().getBlasPeriodicRebuildCount();
        stats.lightUploadCount = m_sceneBridge->getLightUploadCount();
        stats.instanceMappingRevision = m_sceneBridge->getInstanceMappingRevision();
        stats.emissiveTriangleCount = m_sceneBridge->getEmissiveTriCount();
        stats.envCdfActive = m_sceneBridge->isEnvCdfActive();
        stats.rtActive = isRayTracingActive();
        stats.surfaceCacheCellSize = m_sceneBridge->getSurfaceCacheCellSize();
    }
    stats.hardwareSERSupported = (m_context != nullptr) && m_context->hasHardwareSER();
    stats.ptMaxAccumulatedSamples = m_giSettings.maxAccumulatedSamples;
    if (m_giPipeline) {
        stats.frameIndex = m_giPipeline->getAccumulatedFrameIndex();
        stats.modeExclusiveVramBytes = m_giPipeline->getModeExclusiveVramBytes();
        stats.ptAccumulatedSamples = m_giPipeline->getPtAccumulatedSamples();
        stats.ptDispatchCount = m_giPipeline->getPtDispatchCount();
        stats.ptConvergedIdle = m_giPipeline->isPtConvergedIdle();
        stats.hardwareSERActive = m_giPipeline->isHardwareSERActive();
    }
    return stats;
}

void Renderer::resetTemporalHistory() {
    if (m_giPipeline) {
        m_giPipeline->resetTemporalHistory();
    }
}

void Renderer::resetPathTracerAccumulation() {
    if (m_giPipeline) {
        m_giPipeline->resetPathTracerAccumulation();
    }
}

void Renderer::setAnimationPlaying(bool playing) {
    m_animationPlaying = playing;
    if (m_giPipeline) {
        m_giPipeline->setAnimationPlaying(playing);
    }
}

void Renderer::setPathDenoiserMode(usd_vk::PathDenoiserMode mode) {
    if (m_giSettings.ptDenoiserMode != mode) {
        m_giSettings.ptDenoiserMode = mode;
        resetTemporalHistory();
    }
}

void Renderer::setPtMisTestMode(uint32_t misMode) {
    if (m_giPipeline) {
        m_giPipeline->setPtMisTestMode(misMode);
    }
}

bool Renderer::isLumenModeResourcesResident() const {
    return m_giPipeline && m_giPipeline->isLumenModeResourcesResident();
}

bool Renderer::isHardwareSERReady() const {
    return m_giPipeline && m_giPipeline->isHardwareSERReady();
}

bool Renderer::isHardwareSERActive() const {
    return m_giPipeline && m_giPipeline->isHardwareSERActive();
}

bool Renderer::forceEnableSerRgenForTest(VulkanContext& context) {
    return m_giPipeline && m_giPipeline->enableSerPipelineForTest(context);
}

bool Renderer::isPtConvergedIdle() const {
    return m_giPipeline && m_giPipeline->isPtConvergedIdle();
}

uint32_t Renderer::getPtAccumulatedSamples() const {
    return m_giPipeline ? m_giPipeline->getPtAccumulatedSamples() : 0u;
}

uint64_t Renderer::getPtDispatchCount() const {
    return m_giPipeline ? m_giPipeline->getPtDispatchCount() : 0ull;
}

vk::ImageView Renderer::getActiveDepthView() const {
    return m_giPipeline ? m_giPipeline->getActiveDepthView() : vk::ImageView();
}

bool Renderer::capturePathTracerTierAFp32(VulkanContext& context, uint32_t& outWidth, uint32_t& outHeight,
                                          std::vector<float>& outDirect, std::vector<float>& outIndirectDiff,
                                          std::vector<float>& outIndirectSpec) const {
    if (!m_initialized || !m_giPipeline) {
        return false;
    }
    return m_giPipeline->capturePathTracerTierAFp32(context, outWidth, outHeight, outDirect, outIndirectDiff,
                                                    outIndirectSpec);
}

void Renderer::setCameraLens(float fovYDegrees, float nearClip, float farClip) {
    const float clampedFov = std::clamp(fovYDegrees, 10.0f, 150.0f);
    const float clampedNear = std::max(nearClip, 1e-4f);
    const float clampedFar = std::max(farClip, clampedNear + 1.0f);
    if (std::abs(m_cameraFovY - clampedFov) > 1e-3f || std::abs(m_cameraNearClip - clampedNear) > 1e-5f ||
        std::abs(m_cameraFarClip - clampedFar) > 1e-2f) {
        m_cameraFovY = clampedFov;
        m_cameraNearClip = clampedNear;
        m_cameraFarClip = clampedFar;
        m_hasPrevViewProj = false;
        resetTemporalHistory();
    }
}

void Renderer::notifyFramebufferResized(uint32_t width, uint32_t height) {
    m_pendingWidth = width;
    m_pendingHeight = height;
    m_minimized = (width == 0u || height == 0u);
    m_framebufferResized = true;
}

bool Renderer::handleResize(VulkanContext& context) {
    return recreateSwapchain(context);
}

bool Renderer::captureLinearHDR(VulkanContext& context, uint32_t& outWidth, uint32_t& outHeight,
                                std::vector<float>& outRgbaFloat) const {
    if (!m_initialized || !m_giPipeline) {
        return false;
    }
    return m_giPipeline->captureLinearHDR(context, outWidth, outHeight, outRgbaFloat);
}

bool Renderer::captureTonemappedRGBA8(VulkanContext& context, uint32_t& outWidth, uint32_t& outHeight,
                                      std::vector<uint8_t>& outRgba8) const {
    if (!m_initialized || !m_giPipeline) {
        return false;
    }
    return m_giPipeline->captureTonemappedRGBA8(context, m_giSettings, outWidth, outHeight, outRgba8);
}

bool Renderer::saveScreenshotPNG(VulkanContext& context, const std::filesystem::path& outputPath) const {
    if (!m_initialized || !m_giPipeline) {
        return false;
    }
    return m_giPipeline->saveScreenshotPNG(context, m_giSettings, outputPath);
}

bool Renderer::saveScreenshotEXR(VulkanContext& context, const std::filesystem::path& outputPath) const {
    if (!m_initialized || !m_giPipeline) {
        return false;
    }
    return m_giPipeline->saveScreenshotEXR(context, outputPath);
}

void Renderer::recordLegacyScenePass(vk::CommandBuffer cmd, vk::Extent2D extent, uint32_t frameSlot) const {
    VulkanPipeline* activePipeline = (m_wireframeMode && m_wireframePipeline && m_wireframePipeline->getPipeline())
                                         ? m_wireframePipeline.get()
                                         : m_pipeline.get();

    if (!activePipeline || !activePipeline->getPipeline()) {
        return;
    }

    cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, activePipeline->getPipeline());

    vk::Viewport viewport{};
    viewport.setX(0.0f);
    viewport.setY(0.0f);
    viewport.setWidth(static_cast<float>(extent.width));
    viewport.setHeight(static_cast<float>(extent.height));
    viewport.setMinDepth(0.0f);
    viewport.setMaxDepth(1.0f);

    vk::Rect2D scissor{};
    scissor.setOffset({0, 0});
    scissor.setExtent(extent);

    cmd.setViewport(0, 1, &viewport);
    cmd.setScissor(0, 1, &scissor);

    if (frameSlot < m_descriptorSets.size()) {
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, activePipeline->getPipelineLayout(), 0, 1,
                               &m_descriptorSets[frameSlot], 0, nullptr);
    }

    if (m_scene && !m_meshBuffers.empty()) {
        const auto& meshes = m_scene->getMeshes();
        const size_t drawCount = std::min(m_meshBuffers.size(), meshes.size());

        for (size_t i = 0; i < drawCount; ++i) {
            const auto& meshBuf = m_meshBuffers[i];
            if (!meshBuf.valid || !meshes[i].visible || meshBuf.indexBuffer.getIndexCount() == 0) {
                continue;
            }

            vk::Buffer vertexBuffers[] = {meshBuf.vertexBuffer.getBuffer()};
            vk::DeviceSize offsets[] = {0};
            cmd.bindVertexBuffers(0, 1, vertexBuffers, offsets);
            cmd.bindIndexBuffer(meshBuf.indexBuffer.getBuffer(), 0, vk::IndexType::eUint32);

            DrawPushConstants push{};
            push.model = meshes[i].transform;
            const uint8_t selState = (m_selectionOutlineEnabled && i < m_wireframeMeshSelectionState.size())
                                         ? m_wireframeMeshSelectionState[i]
                                         : 0u;
            if (selState == 2u) {
                push.highlightColor = kPrimaryHighlightLinear;
            } else if (selState == 1u) {
                push.highlightColor = kSecondaryHighlightLinear;
            } else {
                push.highlightColor = glm::vec4(0.0f);
            }

            cmd.pushConstants(activePipeline->getPipelineLayout(), vk::ShaderStageFlagBits::eVertex, 0,
                              sizeof(DrawPushConstants), &push);

            cmd.drawIndexed(meshBuf.indexBuffer.getIndexCount(), 1, 0, 0, 0);
        }
    }
}

bool Renderer::captureCompositeRGBA8(VulkanContext& context, uint32_t& outWidth, uint32_t& outHeight,
                                     std::vector<uint8_t>& outRgba8) {
    if (!m_initialized) {
        return false;
    }

    vk::Device device = context.getDevice();
    VmaAllocator allocator = context.getVmaAllocator();
    VulkanSwapchain& swapchain = context.getSwapchain();
    if (!device || allocator == VK_NULL_HANDLE || !swapchain.isInitialized()) {
        return false;
    }

    const vk::Extent2D extent = swapchain.getExtent();
    const vk::Format colorFormat = swapchain.getImageFormat();
    const vk::Format depthFormat = swapchain.getDepthFormat();
    const vk::ImageView depthView = swapchain.getDepthImageView();

    if (extent.width == 0u || extent.height == 0u || colorFormat == vk::Format::eUndefined ||
        depthFormat == vk::Format::eUndefined || !depthView) {
        return false;
    }

    bool swizzleBgra = false;
    switch (colorFormat) {
    case vk::Format::eB8G8R8A8Srgb:
    case vk::Format::eB8G8R8A8Unorm: swizzleBgra = true; break;
    case vk::Format::eR8G8B8A8Srgb:
    case vk::Format::eR8G8B8A8Unorm:
    case vk::Format::eA8B8G8R8SrgbPack32:
    case vk::Format::eA8B8G8R8UnormPack32: swizzleBgra = false; break;
    default:
        SPDLOG_ERROR("Renderer::captureCompositeRGBA8: Unsupported swapchain format {}", vk::to_string(colorFormat));
        return false;
    }

    context.waitIdle();
    syncSelectionMask(context);

    struct CaptureTempResources {
        VulkanContext& ctx;
        vk::Device dev;
        VmaAllocator alloc;
        VkImage offscreenImage = VK_NULL_HANDLE;
        VmaAllocation offscreenAlloc = VK_NULL_HANDLE;
        vk::ImageView offscreenView{};
        vk::RenderPass captureRenderPass{};
        vk::Framebuffer captureFramebuffer{};
        VulkanBuffer staging{};

        ~CaptureTempResources() {
            if (dev) {
                if (captureFramebuffer) {
                    dev.destroyFramebuffer(captureFramebuffer);
                }
                if (captureRenderPass) {
                    dev.destroyRenderPass(captureRenderPass);
                }
                if (offscreenView) {
                    dev.destroyImageView(offscreenView);
                }
            }
            if (offscreenImage != VK_NULL_HANDLE && alloc != VK_NULL_HANDLE) {
                vmaDestroyImage(alloc, offscreenImage, offscreenAlloc);
            }
            staging.cleanup(ctx);
        }
    } temp{context, device, allocator};

    // 1. Create on-demand offscreen color image matching swapchain format & extent
    vk::ImageCreateInfo imgInfo{};
    imgInfo.setImageType(vk::ImageType::e2D);
    imgInfo.setExtent(vk::Extent3D{extent.width, extent.height, 1u});
    imgInfo.setMipLevels(1u);
    imgInfo.setArrayLayers(1u);
    imgInfo.setFormat(colorFormat);
    imgInfo.setTiling(vk::ImageTiling::eOptimal);
    imgInfo.setInitialLayout(vk::ImageLayout::eUndefined);
    imgInfo.setUsage(vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc);
    imgInfo.setSamples(vk::SampleCountFlagBits::e1);
    imgInfo.setSharingMode(vk::SharingMode::eExclusive);
    const VkImageCreateInfo rawImgInfo = static_cast<VkImageCreateInfo>(imgInfo);

    VmaAllocationCreateInfo allocCreateInfo{};
    allocCreateInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

    const VkResult vmaRes =
        vmaCreateImage(allocator, &rawImgInfo, &allocCreateInfo, &temp.offscreenImage, &temp.offscreenAlloc, nullptr);
    if (vmaRes != VK_SUCCESS) {
        SPDLOG_ERROR("Renderer::captureCompositeRGBA8: vmaCreateImage failed ({})", static_cast<int>(vmaRes));
        return false;
    }

    vk::ImageViewCreateInfo viewInfo{};
    viewInfo.setImage(vk::Image(temp.offscreenImage));
    viewInfo.setViewType(vk::ImageViewType::e2D);
    viewInfo.setFormat(colorFormat);
    viewInfo.setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u});
    if (device.createImageView(&viewInfo, nullptr, &temp.offscreenView) != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer::captureCompositeRGBA8: Failed to create offscreen image view");
        return false;
    }

    // 2. Create Vulkan §8.2-compatible render pass (matching swapchain attachment formats,
    //    samples, subpass 0, and single VK_SUBPASS_EXTERNAL -> 0 dependency -> zero pipeline rebuilds!)
    vk::AttachmentDescription colorAttachment{};
    colorAttachment.setFormat(colorFormat);
    colorAttachment.setSamples(vk::SampleCountFlagBits::e1);
    colorAttachment.setLoadOp(vk::AttachmentLoadOp::eClear);
    colorAttachment.setStoreOp(vk::AttachmentStoreOp::eStore);
    colorAttachment.setStencilLoadOp(vk::AttachmentLoadOp::eDontCare);
    colorAttachment.setStencilStoreOp(vk::AttachmentStoreOp::eDontCare);
    colorAttachment.setInitialLayout(vk::ImageLayout::eUndefined);
    colorAttachment.setFinalLayout(vk::ImageLayout::eColorAttachmentOptimal);

    vk::AttachmentDescription depthAttachment{};
    depthAttachment.setFormat(depthFormat);
    depthAttachment.setSamples(vk::SampleCountFlagBits::e1);
    depthAttachment.setLoadOp(vk::AttachmentLoadOp::eClear);
    depthAttachment.setStoreOp(vk::AttachmentStoreOp::eStore);
    depthAttachment.setStencilLoadOp(vk::AttachmentLoadOp::eDontCare);
    depthAttachment.setStencilStoreOp(vk::AttachmentStoreOp::eDontCare);
    depthAttachment.setInitialLayout(vk::ImageLayout::eUndefined);
    depthAttachment.setFinalLayout(vk::ImageLayout::eDepthStencilAttachmentOptimal);

    vk::AttachmentReference colorRef{0u, vk::ImageLayout::eColorAttachmentOptimal};
    vk::AttachmentReference depthRef{1u, vk::ImageLayout::eDepthStencilAttachmentOptimal};

    vk::SubpassDescription subpass{};
    subpass.setPipelineBindPoint(vk::PipelineBindPoint::eGraphics);
    subpass.setColorAttachmentCount(1u);
    subpass.setPColorAttachments(&colorRef);
    subpass.setPDepthStencilAttachment(&depthRef);

    // Match VulkanSwapchain::createRenderPass (dependencyCount == 1) per Vulkan §8.2 render-pass compatibility;
    // color layout transition to eTransferSrcOptimal is performed via explicit pipeline barrier after endRenderPass().
    vk::SubpassDependency dependency{};
    dependency.setSrcSubpass(VK_SUBPASS_EXTERNAL);
    dependency.setDstSubpass(0u);
    dependency.setSrcStageMask(vk::PipelineStageFlagBits::eColorAttachmentOutput |
                               vk::PipelineStageFlagBits::eEarlyFragmentTests |
                               vk::PipelineStageFlagBits::eLateFragmentTests);
    dependency.setSrcAccessMask(vk::AccessFlagBits::eDepthStencilAttachmentWrite);
    dependency.setDstStageMask(vk::PipelineStageFlagBits::eColorAttachmentOutput |
                               vk::PipelineStageFlagBits::eEarlyFragmentTests |
                               vk::PipelineStageFlagBits::eLateFragmentTests);
    dependency.setDstAccessMask(vk::AccessFlagBits::eColorAttachmentWrite |
                                vk::AccessFlagBits::eDepthStencilAttachmentRead |
                                vk::AccessFlagBits::eDepthStencilAttachmentWrite);

    const std::array<vk::AttachmentDescription, 2> attachments = {colorAttachment, depthAttachment};
    vk::RenderPassCreateInfo rpInfo{};
    rpInfo.setAttachmentCount(static_cast<uint32_t>(attachments.size()));
    rpInfo.setPAttachments(attachments.data());
    rpInfo.setSubpassCount(1u);
    rpInfo.setPSubpasses(&subpass);
    rpInfo.setDependencyCount(1u);
    rpInfo.setPDependencies(&dependency);

    if (device.createRenderPass(&rpInfo, nullptr, &temp.captureRenderPass) != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer::captureCompositeRGBA8: Failed to create capture render pass");
        return false;
    }

    const std::array<vk::ImageView, 2> fbAttachments = {temp.offscreenView, depthView};
    vk::FramebufferCreateInfo fbInfo{};
    fbInfo.setRenderPass(temp.captureRenderPass);
    fbInfo.setAttachmentCount(static_cast<uint32_t>(fbAttachments.size()));
    fbInfo.setPAttachments(fbAttachments.data());
    fbInfo.setWidth(extent.width);
    fbInfo.setHeight(extent.height);
    fbInfo.setLayers(1u);

    if (device.createFramebuffer(&fbInfo, nullptr, &temp.captureFramebuffer) != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer::captureCompositeRGBA8: Failed to create capture framebuffer");
        return false;
    }

    // 3. Allocate mapped staging buffer for CPU readback
    const size_t pixelCount = static_cast<size_t>(extent.width) * extent.height;
    const vk::DeviceSize byteSize = pixelCount * 4u;
    if (!temp.staging.createVma(context, byteSize, vk::BufferUsageFlagBits::eTransferDst,
                                VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                vk::MemoryPropertyFlagBits::eHostVisible)) {
        SPDLOG_ERROR("Renderer::captureCompositeRGBA8: Failed to create staging buffer");
        return false;
    }

    // 4. Replay tonemap/wireframe + overlay callback into offscreen color image, then copy to staging
    auto cmdScope = context.acquireSingleTimeCommands();
    if (!cmdScope) {
        SPDLOG_ERROR("Renderer::captureCompositeRGBA8: Failed to begin single-time command buffer");
        return false;
    }
    vk::CommandBuffer cmd = cmdScope.get();

    std::array<vk::ClearValue, 2> clearValues{};
    clearValues[0].color = vk::ClearColorValue(std::array<float, 4>{0.04f, 0.05f, 0.07f, 1.0f});
    clearValues[1].depthStencil = vk::ClearDepthStencilValue(1.0f, 0u);

    vk::RenderPassBeginInfo rpBegin{};
    rpBegin.setRenderPass(temp.captureRenderPass);
    rpBegin.setFramebuffer(temp.captureFramebuffer);
    rpBegin.setRenderArea(vk::Rect2D{{0, 0}, extent});
    rpBegin.setClearValueCount(static_cast<uint32_t>(clearValues.size()));
    rpBegin.setPClearValues(clearValues.data());

    cmd.beginRenderPass(rpBegin, vk::SubpassContents::eInline);

    const bool useGIPipeline = (!m_wireframeMode && m_giPipeline && m_giPipeline->isInitialized() && m_sceneBridge);
    if (useGIPipeline) {
        m_giPipeline->recordTonemapPass(cmd, extent, m_giSettings, nullptr, 0u);
        m_giPipeline->recordSelectionHighlightPass(cmd, context, extent, 0u, m_selectionOutlineEnabled, nullptr);
    } else {
        const uint32_t lastFrameSlot = (m_currentFrame + MAX_FRAMES_IN_FLIGHT - 1u) % MAX_FRAMES_IN_FLIGHT;
        recordLegacyScenePass(cmd, extent, lastFrameSlot);
    }

    if (m_overlayRenderCallback) {
        m_overlayRenderCallback(cmd);
    }

    cmd.endRenderPass();

    vk::ImageMemoryBarrier toTransferSrc{};
    toTransferSrc.setSrcAccessMask(vk::AccessFlagBits::eColorAttachmentWrite);
    toTransferSrc.setDstAccessMask(vk::AccessFlagBits::eTransferRead);
    toTransferSrc.setOldLayout(vk::ImageLayout::eColorAttachmentOptimal);
    toTransferSrc.setNewLayout(vk::ImageLayout::eTransferSrcOptimal);
    toTransferSrc.setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    toTransferSrc.setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    toTransferSrc.setImage(vk::Image(temp.offscreenImage));
    toTransferSrc.setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u});
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::PipelineStageFlagBits::eTransfer,
                        vk::DependencyFlags{}, {}, {}, toTransferSrc);

    vk::BufferImageCopy region{};
    region.setImageSubresource(vk::ImageSubresourceLayers{vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u});
    region.setImageExtent(vk::Extent3D{extent.width, extent.height, 1u});
    cmd.copyImageToBuffer(vk::Image(temp.offscreenImage), vk::ImageLayout::eTransferSrcOptimal,
                          temp.staging.getBuffer(), 1u, &region);

    if (!cmdScope.submitAndWait()) {
        SPDLOG_ERROR("Renderer::captureCompositeRGBA8: submitAndWait failed");
        return false;
    }

    // 5. Read back, swizzle BGRA -> RGBA if required, and force opaque alpha
    VmaAllocationInfo allocInfo{};
    vmaGetAllocationInfo(allocator, temp.staging.getAllocation(), &allocInfo);
    vmaInvalidateAllocation(allocator, temp.staging.getAllocation(), 0, byteSize);

    const auto* srcBytes = static_cast<const uint8_t*>(allocInfo.pMappedData);
    if (!srcBytes) {
        SPDLOG_ERROR("Renderer::captureCompositeRGBA8: Staging buffer not mapped");
        return false;
    }

    outWidth = extent.width;
    outHeight = extent.height;
    outRgba8.resize(pixelCount * 4u);

    if (swizzleBgra) {
        for (size_t p = 0; p < pixelCount; ++p) {
            const size_t idx = p * 4u;
            outRgba8[idx + 0u] = srcBytes[idx + 2u];
            outRgba8[idx + 1u] = srcBytes[idx + 1u];
            outRgba8[idx + 2u] = srcBytes[idx + 0u];
            outRgba8[idx + 3u] = 255u;
        }
    } else {
        for (size_t p = 0; p < pixelCount; ++p) {
            const size_t idx = p * 4u;
            outRgba8[idx + 0u] = srcBytes[idx + 0u];
            outRgba8[idx + 1u] = srcBytes[idx + 1u];
            outRgba8[idx + 2u] = srcBytes[idx + 2u];
            outRgba8[idx + 3u] = 255u;
        }
    }

    return true;
}

bool Renderer::saveCompositeScreenshotPNG(VulkanContext& context, const std::filesystem::path& outputPath) {
    uint32_t w = 0u;
    uint32_t h = 0u;
    std::vector<uint8_t> rgba8;
    if (!captureCompositeRGBA8(context, w, h, rgba8)) {
        return false;
    }
    if (outputPath.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(outputPath.parent_path(), ec);
    }
    const int ok = stbi_write_png(outputPath.string().c_str(), static_cast<int>(w), static_cast<int>(h), 4,
                                  rgba8.data(), static_cast<int>(w * 4u));
    if (ok == 0) {
        SPDLOG_ERROR("Renderer: stbi_write_png failed for '{}'", outputPath.string());
        return false;
    }
    SPDLOG_INFO("Renderer: Saved composite PNG screenshot '{}' ({}x{})", outputPath.string(), w, h);
    return true;
}

usd_vk::GpuFrameUniforms Renderer::buildGIFrameUniforms(vk::Extent2D renderExtent, vk::Extent2D displayExtent,
                                                        float time, glm::mat4& outUnjitteredViewProj) {
    usd_vk::GpuFrameUniforms ubo{};

    const float rw = static_cast<float>(std::max(1u, renderExtent.width));
    const float rh = static_cast<float>(std::max(1u, renderExtent.height));
    const float dw = static_cast<float>(std::max(1u, displayExtent.width));
    const float dh = static_cast<float>(std::max(1u, displayExtent.height));
    const float aspect = dw / dh;

    glm::vec3 cameraPos{2.0f, 2.0f, 2.0f};
    glm::mat4 projUnjittered{1.0f};
    if (m_camera) {
        ubo.view = m_camera->getViewMatrix();
        projUnjittered = m_camera->getProjectionMatrix(aspect, m_cameraFovY, m_cameraNearClip, m_cameraFarClip);
        cameraPos = m_camera->getPosition();
    } else {
        ubo.view = glm::lookAt(cameraPos, glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        projUnjittered = glm::perspectiveRH_ZO(glm::radians(m_cameraFovY), aspect, m_cameraNearClip, m_cameraFarClip);
        projUnjittered[1][1] *= -1.0f;
    }

    const glm::mat4 unjitteredVP = projUnjittered * ubo.view;
    outUnjitteredViewProj = unjitteredVP;

    // Apply 16-phase Halton (2, 3) sub-pixel camera jitter ONLY when TemporalUpscaler is active
    // and NOT during stationary progressive PathTracer accumulation (which owns Sample-0 center lock
    // + R2 sub-pixel anti-aliasing).
    ubo.proj = projUnjittered;
    glm::vec2 currJitterUV{0.0f, 0.0f};
    const bool stationaryPathTracer = (m_giSettings.renderMode == RenderMode::PathTracer && !m_animationPlaying);
    if (m_giPipeline && m_giPipeline->isUpscalerActive() && !stationaryPathTracer) {
        const uint32_t frameIdx = m_giPipeline->getAccumulatedFrameIndex();
        const glm::vec2 jitterPx = TemporalUpscaler::computeJitterPixels(frameIdx);
        currJitterUV = glm::vec2(jitterPx.x / rw, jitterPx.y / rh);
        const glm::vec2 jitterNDC =
            TemporalUpscaler::computeJitterNDC(frameIdx, renderExtent.width, renderExtent.height);
        ubo.proj[2][0] += jitterNDC.x;
        ubo.proj[2][1] += jitterNDC.y;
    }

    ubo.invView = glm::inverse(ubo.view);
    ubo.invProj = glm::inverse(ubo.proj);
    ubo.viewProj = ubo.proj * ubo.view;

    glm::vec3 camFwd(-ubo.view[0][2], -ubo.view[1][2], -ubo.view[2][2]);
    const float fwdLen = glm::length(camFwd);
    camFwd = (fwdLen > 1e-6f) ? (camFwd / fwdLen) : glm::vec3(0.0f, 0.0f, -1.0f);

    // Scene-scaled camera-cut threshold prevents false history resets during normal large-scene camera orbits
    const float sceneExtent = m_sceneBridge ? std::max(m_sceneBridge->getSceneExtent(), 1.0f) : 5.0f;
    const float cutDist = std::max(sceneExtent * 1.25f, 15.0f);
    const bool cameraCut = !m_hasPrevViewProj || (glm::length(cameraPos - m_prevCameraPos) > cutDist) ||
                           (glm::dot(camFwd, m_prevCameraForward) < 0.7071f);

    if (cameraCut) {
        ubo.prevViewProj = unjitteredVP;
        m_prevJitterUV = currJitterUV;
        m_hasPrevViewProj = true;
        if (m_giPipeline) {
            m_giPipeline->resetTemporalHistory();
        }
    } else {
        ubo.prevViewProj = m_prevViewProj;
    }

    ubo.jitterParams = glm::vec4(currJitterUV, m_prevJitterUV);
    m_prevViewProj = unjitteredVP;
    m_prevCameraPos = cameraPos;
    m_prevCameraForward = camFwd;
    m_prevJitterUV = currJitterUV;

    ubo.cameraPosTime = glm::vec4(cameraPos, time);
    ubo.viewportParams = glm::vec4(rw, rh, 1.0f / rw, 1.0f / rh);

    if (m_sceneBridge) {
        const glm::vec3 center = m_sceneBridge->getSceneCenter();
        ubo.sceneCenterCell = glm::vec4(center, m_sceneBridge->getSurfaceCacheCellSize());
        ubo.counts =
            glm::uvec4(m_sceneBridge->getLightCount(), m_sceneBridge->getMaterialCount(),
                       m_sceneBridge->getInstanceCount(), m_giPipeline ? m_giPipeline->getAccumulatedFrameIndex() : 0u);
    } else {
        ubo.sceneCenterCell = glm::vec4(0.0f, 0.0f, 0.0f, 0.075f);
        ubo.counts = glm::uvec4(0u, 0u, 0u, 0u);
    }

    float effectiveNormalBias = std::clamp(m_giSettings.normalBias, 0.0005f, 0.05f);
    if (m_sceneBridge && m_sceneBridge->getSceneExtent() < 0.5f) {
        effectiveNormalBias = std::min(effectiveNormalBias, std::max(m_sceneBridge->getSceneExtent() * 0.002f, 1e-5f));
    }

    ubo.giParams0 = glm::vec4(std::clamp(m_giSettings.giIntensity, 0.0f, 8.0f),
                              std::clamp(m_giSettings.maxTraceDistance, 1.0f, 500.0f),
                              std::clamp(m_giSettings.temporalBlendAlpha, 0.01f, 1.0f), effectiveNormalBias);
    ubo.giParams1 = glm::vec4(std::clamp(m_giSettings.exposure, 1e-5f, 1000.0f),
                              static_cast<float>(std::clamp(m_giSettings.giBounceCount, 0u, 8u)), m_cameraNearClip,
                              m_cameraFarClip);

    uint32_t bitFlags = 0u;
    if (isRayTracingActive()) {
        bitFlags |= usd_vk::kFrameFlagRTActive;
    }
    if (m_giSettings.enableSSGI) {
        bitFlags |= usd_vk::kFrameFlagSSGIEnabled;
    }
    if (m_giSettings.enableSurfaceCache) {
        bitFlags |= usd_vk::kFrameFlagCacheEnabled;
    }
    if (m_giSettings.enableDenoise) {
        bitFlags |= usd_vk::kFrameFlagDenoiseEnabled;
    }

    const float renderScale = std::clamp(rw / std::max(dw, 1.0f), 0.5f, 1.0f);
    const uint32_t rsFixed = static_cast<uint32_t>(std::lround(renderScale * 1024.0f));
    const uint32_t packedRaysAndScale =
        (std::clamp(m_giSettings.raysPerPixel, 1u, 8u) & 0xFFu) | ((rsFixed & 0xFFFFu) << 8u);

    ubo.flags = glm::uvec4(static_cast<uint32_t>(m_giSettings.renderMode),
                           static_cast<uint32_t>(m_giSettings.debugView), bitFlags, packedRaysAndScale);

    return ubo;
}

void Renderer::setPeriodicBlasRebuildInterval(uint32_t interval) {
    if (m_sceneBridge) {
        m_sceneBridge->setPeriodicBlasRebuildInterval(interval);
    }
}

bool Renderer::render(VulkanContext& context, float time) {
    if (!m_initialized || context.isDeviceLost()) {
        return false;
    }

    vk::Device device = context.getDevice();
    VulkanSwapchain& swapchain = context.getSwapchain();

    if (m_minimized) {
        return true;
    }

    if (m_framebufferResized || context.getFramebufferResized()) {
        if (!recreateSwapchain(context)) {
            return !context.isDeviceLost();
        }
    }

    // Apply pending upscaler configuration changes (may resize internal render targets)
    if (m_upscalerConfigDirty && m_giPipeline && m_giPipeline->isInitialized()) {
        if (!m_giPipeline->setUpscalerConfig(context, m_upscalerConfig)) {
            SPDLOG_ERROR("Renderer: Failed to apply upscaler configuration");
            if (context.isDeviceLost()) {
                return false;
            }
        }
        m_upscalerConfigDirty = false;
    }

    // Poll live GLSL shader hot-reload file watcher (~0.25s interval)
    if (m_shaderHotReloadEnabled) {
        pollShaderHotReload(context, /*forceImmediate=*/false);
    }

    // Apply runtime Hardware RT toggle cleanly
    if (m_rtModeDirty && m_sceneBridge) {
        context.waitIdle();
        if (context.isDeviceLost()) {
            return false;
        }
        m_sceneBridge->setRayTracingEnabled(context, !m_giSettings.forceDisableRT);
        m_rtModeDirty = false;
        m_descriptorsDirty = true;
        m_cullInstancesDirty = true;
        if (m_giPipeline) {
            m_giPipeline->resetTemporalHistory();
            m_giPipeline->requestClearSurfaceCache();
        }
    }

    // Cold scene sync BEFORE acquireNextImage (scene load/unload, geometry topology rebuild, RT/MaterialX toggle)
    if (m_sceneBridge && m_sceneBridge->needsColdSync(m_scene)) {
        const auto syncFlags = m_sceneBridge->syncScene(context, m_scene);
        if (context.isDeviceLost()) {
            return false;
        }
        if (syncFlags.descriptorsDirty || syncFlags.bindlessTexturesDirty || m_descriptorsDirty) {
            if (m_giPipeline) {
                context.waitIdle();
                const bool rewriteBindless =
                    syncFlags.geometryRebuilt || syncFlags.bindlessTexturesDirty || m_descriptorsDirty;
                m_giPipeline->updateSceneDescriptors(context, *m_sceneBridge, rewriteBindless);
            }
            m_descriptorsDirty = false;
        }
        if (syncFlags.cullInstancesDirty || m_cullInstancesDirty) {
            if (m_giPipeline) {
                m_giPipeline->stageCullInstances(context, *m_sceneBridge);
            }
            m_cullInstancesDirty = false;
        }
        if (syncFlags.clearSurfaceCache && m_giPipeline) {
            m_giPipeline->requestClearSurfaceCache();
        }
        if (syncFlags.resetHistory && m_giPipeline) {
            m_giPipeline->resetTemporalHistory();
        } else if ((syncFlags.transformsUpdated || syncFlags.lightsChanged) && m_giPipeline) {
            m_giPipeline->notifySceneDynamic(syncFlags.lightsChanged);
        }
        m_sceneDirty = false;
    } else if (m_descriptorsDirty && m_sceneBridge && m_giPipeline) {
        context.waitIdle();
        if (context.isDeviceLost()) {
            return false;
        }
        m_giPipeline->updateSceneDescriptors(context, *m_sceneBridge, /*forceUpdateBindless=*/true);
        m_descriptorsDirty = false;
    }

    // Opportunistically harvest the other frame-in-flight slot's pick result if its fence already signaled (1-frame latency!)
    {
        const uint32_t otherSlot = (m_currentFrame + 1u) % MAX_FRAMES_IN_FLIGHT;
        if (m_inFlightPicks[otherSlot].kind != InFlightPickKind::None) {
            const VkResult fenceStatus =
                vkGetFenceStatus(static_cast<VkDevice>(device), static_cast<VkFence>(m_inFlightFences[otherSlot]));
            if (fenceStatus == VK_SUCCESS) {
                collectCompletedPickSlot(context, otherSlot);
            } else if (context.checkDeviceLost(fenceStatus, "Renderer::getFenceStatus")) {
                return false;
            }
        }
    }

    // Rebuild legacy VMA mesh buffers lazily when Wireframe mode is active
    if (m_wireframeMode && (m_wireframeSceneDirty || (m_scene && m_meshBuffers.size() != m_scene->getMeshCount()))) {
        context.waitIdle();
        if (context.isDeviceLost()) {
            return false;
        }
        if (m_scene) {
            createMeshBuffers(context, m_scene);
        } else {
            destroyMeshBuffers(context);
        }
        m_wireframeSceneDirty = false;
    }

    // Wait for the previous frame using this frame-in-flight slot (bounded wait; prevents host lockup)
    const vk::Result waitRes = context.waitForFenceBounded(m_inFlightFences[m_currentFrame], /*isSingleTime=*/false,
                                                           "Renderer::inFlightFence");
    if (waitRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: waitForFenceBounded failed: {}", vk::to_string(waitRes));
        return false;
    }

    // Collect completed GPU profiler timestamps, cull count, & async pick readback for this completed frame slot (0 stalls!)
    if (m_gpuProfiler && m_profilerSlotRecorded[m_currentFrame]) {
        m_gpuProfiler->collectResults(device, m_currentFrame, nullptr, /*waitForResults=*/true);
        m_profilerSlotRecorded[m_currentFrame] = false;
        if (context.isDeviceLost()) {
            return false;
        }
    }
    if (m_giPipeline && m_giPipeline->isInitialized()) {
        m_giPipeline->collectCompletedCullStats(context, m_currentFrame);
    }
    collectCompletedPickSlot(context, m_currentFrame);

    // Acquire next swapchain image
    uint32_t imageIndex = 0;
    vk::Result acquireRes =
        swapchain.acquireNextImage(context, m_imageAvailable[m_currentFrame], imageIndex, UINT64_MAX);

    if (acquireRes == vk::Result::eErrorOutOfDateKHR) {
        SPDLOG_DEBUG("Renderer: acquireNextImageKHR returned eErrorOutOfDateKHR; recreating swapchain");
        recreateSwapchain(context);
        return !context.isDeviceLost();
    }
    const bool suboptimalAcquire = (acquireRes == vk::Result::eSuboptimalKHR);
    if (acquireRes != vk::Result::eSuccess && !suboptimalAcquire) {
        (void)context.checkDeviceLost(acquireRes, "Renderer::acquireNextImage");
        SPDLOG_ERROR("Renderer: acquireNextImageKHR failed: {}", vk::to_string(acquireRes));
        return false;
    }

    if (imageIndex < m_imagesInFlight.size() && m_imagesInFlight[imageIndex]) {
        const vk::Result imgWait = context.waitForFenceBounded(m_imagesInFlight[imageIndex], /*isSingleTime=*/false,
                                                               "Renderer::imageInFlightFence");
        if (imgWait != vk::Result::eSuccess) {
            SPDLOG_ERROR("Renderer: waitForFenceBounded (image-in-flight) failed: {}", vk::to_string(imgWait));
            return false;
        }
    }

    // Hot per-frame scene staging (0 waitIdle, 0 single-time submits, 0 descriptor writes on steady-state frames!)
    if (m_sceneBridge) {
        const auto syncFlags = m_sceneBridge->syncSceneForFrame(context, m_scene, m_currentFrame);
        if (context.isDeviceLost()) {
            m_sceneBridge->discardPendingFrameUpdates();
            return false;
        }
        if (syncFlags.descriptorsDirty || syncFlags.bindlessTexturesDirty || m_descriptorsDirty) {
            if (m_giPipeline) {
                context.waitIdle();
                if (context.isDeviceLost()) {
                    m_sceneBridge->discardPendingFrameUpdates();
                    return false;
                }
                const bool rewriteBindless =
                    syncFlags.geometryRebuilt || syncFlags.bindlessTexturesDirty || m_descriptorsDirty;
                m_giPipeline->updateSceneDescriptors(context, *m_sceneBridge, rewriteBindless);
            }
            m_descriptorsDirty = false;
        }
        if (syncFlags.cullInstancesDirty || m_cullInstancesDirty) {
            if (m_giPipeline) {
                m_giPipeline->stageCullInstances(context, *m_sceneBridge);
            }
            m_cullInstancesDirty = false;
        }
        if (syncFlags.clearSurfaceCache && m_giPipeline) {
            m_giPipeline->requestClearSurfaceCache();
        }
        if (syncFlags.resetHistory && m_giPipeline) {
            m_giPipeline->resetTemporalHistory();
        } else if ((syncFlags.transformsUpdated || syncFlags.lightsChanged) && m_giPipeline) {
            m_giPipeline->notifySceneDynamic(syncFlags.lightsChanged);
        }
        m_sceneDirty = false;
    }

    // Re-upload 2-bit selection bitmask ONLY when SelectionSet::revision() or instance mapping changed
    syncSelectionMask(context);
    if (!m_pendingMarqueePicks.empty() && m_giPipeline && m_giPipeline->isInitialized() && m_sceneBridge) {
        (void)m_giPipeline->ensureMarqueeCapacity(context, m_sceneBridge->getInstanceCount());
    }

    vk::Extent2D extent = swapchain.getExtent();

    if (m_wireframeMode) {
        updateFrameUniforms(context, m_currentFrame, time);
    }

    const bool useGIPipeline = (!m_wireframeMode && m_giPipeline && m_giPipeline->isInitialized() && m_sceneBridge);
    usd_vk::GpuFrameUniforms giUbo{};
    glm::mat4 unjitteredViewProj{1.0f};
    if (useGIPipeline) {
        giUbo = buildGIFrameUniforms(m_giPipeline->getRenderExtent(), extent, time, unjitteredViewProj);
    }

    // Optional Async Compute Queue pre-pass (GPU Frustum Culling synchronized via timeline semaphore)
    bool asyncCullSubmitted = false;
    uint64_t asyncComputeSignalVal = 0ull;
    if (useGIPipeline && m_asyncComputeEnabled && m_asyncCompute && m_asyncCompute->isInitialized() &&
        m_giPipeline->canDispatchAsyncComputeCull(context, *m_sceneBridge)) {
        vk::CommandBuffer computeCmd = m_asyncCompute->beginComputeCommands(m_currentFrame);
        if (computeCmd) {
            m_giPipeline->recordAsyncComputeCull(computeCmd, context, unjitteredViewProj, m_currentFrame);
            asyncComputeSignalVal = m_asyncCompute->submitCompute(m_currentFrame, m_lastGraphicsTimelineVal,
                                                                  vk::PipelineStageFlagBits::eTransfer |
                                                                      vk::PipelineStageFlagBits::eComputeShader);
            asyncCullSubmitted = (asyncComputeSignalVal > 0ull);
            if (!asyncCullSubmitted) {
                m_giPipeline->invalidateCullSlot(m_currentFrame);
            }
        }
        if (context.isDeviceLost()) {
            if (m_sceneBridge) {
                m_sceneBridge->discardPendingFrameUpdates();
            }
            return false;
        }
    }

    // Record graphics command buffer for this frame-in-flight (zero throwing Vulkan-Hpp calls)
    vk::CommandBuffer cmd = m_commandBuffers[m_currentFrame];
    const VkResult resetCmdRes = vkResetCommandBuffer(static_cast<VkCommandBuffer>(cmd), 0u);
    if (resetCmdRes != VK_SUCCESS) {
        (void)context.checkDeviceLost(resetCmdRes, "Renderer::resetCommandBuffer");
        if (m_sceneBridge) {
            m_sceneBridge->discardPendingFrameUpdates();
        }
        SPDLOG_ERROR("Renderer: vkResetCommandBuffer failed: {}", static_cast<int>(resetCmdRes));
        return false;
    }

    vk::CommandBufferBeginInfo beginInfo{};
    beginInfo.setFlags(vk::CommandBufferUsageFlagBits::eOneTimeSubmit);
    vk::Result beginRes = cmd.begin(&beginInfo);
    if (beginRes != vk::Result::eSuccess) {
        (void)context.checkDeviceLost(beginRes, "Renderer::beginCommandBuffer");
        if (m_sceneBridge) {
            m_sceneBridge->discardPendingFrameUpdates();
        }
        SPDLOG_ERROR("Renderer: commandBuffer.begin failed: {}", vk::to_string(beginRes));
        return false;
    }

    m_profilerSlotRecorded[m_currentFrame] = false;
    if (m_gpuProfiler) {
        m_gpuProfiler->beginFrame(cmd, m_currentFrame);
    }

    if (useGIPipeline) {
        m_giPipeline->recordPreSwapchainPasses(cmd, context, m_currentFrame, *m_sceneBridge, giUbo, unjitteredViewProj,
                                               m_giSettings, m_gpuProfiler.get(), asyncCullSubmitted);
    } else if (m_sceneBridge && m_sceneBridge->hasPendingFrameUpdates()) {
        // Keep GPU scene SSBOs, dynamic vertices, and TLAS synchronized even while in Wireframe mode
        if (m_gpuProfiler)
            m_gpuProfiler->beginScope(cmd, m_currentFrame, "SceneSync");
        m_sceneBridge->recordPendingFrameUpdates(cmd, context, m_currentFrame);
        if (m_gpuProfiler)
            m_gpuProfiler->endScope(cmd, m_currentFrame, "SceneSync");
    }

    // Record at most ONE async GPU pick or marquee pass into this frame-in-flight slot (0 waitIdle!)
    bool recordedGpuPick = false;
    while (!m_pendingPointPicks.empty()) {
        GpuPickRequest req = std::move(m_pendingPointPicks.front());
        m_pendingPointPicks.pop_front();

        const bool useGBufferPick = useGIPipeline && !req.forceRaycast && !req.skipTransparentGlass &&
                                    req.excludeSceneInstances.empty() && m_sceneBridge->getInstanceCount() > 0u;

        if (useGBufferPick &&
            m_giPipeline->recordPointPickCopy(cmd, m_currentFrame, req.normU, req.normV, m_gpuProfiler.get())) {
            InFlightPickSlot& slotInfo = m_inFlightPicks[m_currentFrame];
            slotInfo.kind = InFlightPickKind::PointGBuffer;
            slotInfo.op = req.op;
            slotInfo.userTag = req.userTag;
            slotInfo.mappingRevision = m_sceneBridge->getInstanceMappingRevision();
            slotInfo.instanceCount = m_sceneBridge->getInstanceCount();
            slotInfo.wordCount = 0u;
            recordedGpuPick = true;
            break;
        }

        if (m_giPipeline && m_sceneBridge &&
            m_giPipeline->canDispatchRayPick(*m_sceneBridge, m_giSettings.forceDisableRT)) {
            std::vector<uint32_t> excludeGpuIds;
            excludeGpuIds.reserve(req.excludeSceneInstances.size());
            for (uint32_t sceneIdx : req.excludeSceneInstances) {
                if (const auto gpuId = m_sceneBridge->mapSceneIndexToGpuInstance(sceneIdx)) {
                    excludeGpuIds.push_back(*gpuId);
                }
            }
            if (excludeGpuIds.size() <= 16u) {
                glm::vec3 origin{0.0f};
                glm::vec3 dir{0.0f, 0.0f, -1.0f};
                float tMin = 1e-4f;
                float tMax = m_cameraFarClip;
                computeUnjitteredCameraRay(extent, req.normU, req.normV, origin, dir, tMin, tMax);

                if (m_giPipeline->recordRayPick(cmd, m_currentFrame, origin, dir, tMin, tMax, req.skipTransparentGlass,
                                                excludeGpuIds, m_sceneBridge->getInstanceCount(),
                                                m_sceneBridge->getMaterialCount(), m_gpuProfiler.get())) {
                    InFlightPickSlot& slotInfo = m_inFlightPicks[m_currentFrame];
                    slotInfo.kind = InFlightPickKind::PointRay;
                    slotInfo.op = req.op;
                    slotInfo.userTag = req.userTag;
                    slotInfo.mappingRevision = m_sceneBridge->getInstanceMappingRevision();
                    slotInfo.instanceCount = m_sceneBridge->getInstanceCount();
                    slotInfo.wordCount = 0u;
                    recordedGpuPick = true;
                    break;
                }
            }
        }

        const GpuPickResult cpuRes = pickPointCPU(extent, req.normU, req.normV, req.op, req.skipTransparentGlass,
                                                  req.excludeSceneInstances, req.userTag);
        if (m_pickResultCallback) {
            m_pickResultCallback(cpuRes);
        }
        if (m_selectionMaskDirty) {
            syncSelectionMask(context);
        }
    }

    if (!recordedGpuPick) {
        while (!m_pendingMarqueePicks.empty()) {
            GpuMarqueeRequest req = std::move(m_pendingMarqueePicks.front());
            m_pendingMarqueePicks.pop_front();

            if (useGIPipeline && m_sceneBridge->getInstanceCount() > 0u) {
                uint32_t wordCount = 0u;
                if (m_giPipeline->recordMarqueePick(cmd, m_currentFrame, req.normU0, req.normV0, req.normU1, req.normV1,
                                                    m_sceneBridge->getInstanceCount(), wordCount,
                                                    m_gpuProfiler.get())) {
                    InFlightPickSlot& slotInfo = m_inFlightPicks[m_currentFrame];
                    slotInfo.kind = InFlightPickKind::Marquee;
                    slotInfo.op = req.op;
                    slotInfo.userTag = req.userTag;
                    slotInfo.mappingRevision = m_sceneBridge->getInstanceMappingRevision();
                    slotInfo.instanceCount = m_sceneBridge->getInstanceCount();
                    slotInfo.wordCount = wordCount;
                    break;
                }
                GpuPickResult emptyRes{};
                emptyRes.isMarquee = true;
                emptyRes.op = req.op;
                emptyRes.userTag = req.userTag;
                if (m_pickResultCallback) {
                    m_pickResultCallback(emptyRes);
                }
                if (m_selectionMaskDirty) {
                    syncSelectionMask(context);
                }
                continue;
            }

            const GpuPickResult cpuRes =
                pickMarqueeCPU(extent, req.normU0, req.normV0, req.normU1, req.normV1, req.op, req.userTag);
            if (m_pickResultCallback) {
                m_pickResultCallback(cpuRes);
            }
            if (m_selectionMaskDirty) {
                syncSelectionMask(context);
            }
        }
    }

    // Begin Swapchain Render Pass (Tonemap composite + Selection Outline OR Wireframe + Dear ImGui overlay)
    std::array<vk::ClearValue, 2> clearValues{};
    clearValues[0].color = vk::ClearColorValue(std::array<float, 4>{0.04f, 0.05f, 0.07f, 1.0f});
    clearValues[1].depthStencil = vk::ClearDepthStencilValue(1.0f, 0);

    vk::RenderPassBeginInfo renderPassInfo{};
    renderPassInfo.setRenderPass(m_renderPass);
    renderPassInfo.setFramebuffer(m_framebuffers[imageIndex]);
    renderPassInfo.setRenderArea(vk::Rect2D{{0, 0}, extent});
    renderPassInfo.setClearValueCount(static_cast<uint32_t>(clearValues.size()));
    renderPassInfo.setPClearValues(clearValues.data());

    cmd.beginRenderPass(renderPassInfo, vk::SubpassContents::eInline);

    if (useGIPipeline) {
        m_giPipeline->recordTonemapPass(cmd, extent, m_giSettings, m_gpuProfiler.get(), m_currentFrame);
        m_giPipeline->recordSelectionHighlightPass(cmd, context, extent, m_currentFrame, m_selectionOutlineEnabled,
                                                   m_gpuProfiler.get());
    } else {
        recordLegacyScenePass(cmd, extent, m_currentFrame);
    }

    // Record injected UI overlay inside the shared swapchain render pass
    if (m_overlayRenderCallback) {
        if (m_gpuProfiler)
            m_gpuProfiler->beginScope(cmd, m_currentFrame, "ImGui");
        m_overlayRenderCallback(cmd);
        if (m_gpuProfiler)
            m_gpuProfiler->endScope(cmd, m_currentFrame, "ImGui");
    }

    cmd.endRenderPass();
    const VkResult endCmdRes = vkEndCommandBuffer(static_cast<VkCommandBuffer>(cmd));
    if (endCmdRes != VK_SUCCESS) {
        (void)context.checkDeviceLost(endCmdRes, "Renderer::endCommandBuffer");
        if (m_gpuProfiler) {
            m_gpuProfiler->cancelFrame(m_currentFrame);
        }
        if (m_sceneBridge) {
            m_sceneBridge->discardPendingFrameUpdates();
        }
        if (m_giPipeline && !asyncCullSubmitted) {
            m_giPipeline->invalidateCullSlot(m_currentFrame);
        }
        m_inFlightPicks[m_currentFrame] = InFlightPickSlot{};
        SPDLOG_ERROR("Renderer: vkEndCommandBuffer failed: {}", static_cast<int>(endCmdRes));
        return false;
    }

    // Reset the frame-in-flight fence strictly AFTER recording succeeded so any prior failure leaves it signaled
    const VkFence rawInFlightFence = static_cast<VkFence>(m_inFlightFences[m_currentFrame]);
    const VkResult resetFenceRes = vkResetFences(static_cast<VkDevice>(device), 1u, &rawInFlightFence);
    if (resetFenceRes != VK_SUCCESS) {
        (void)context.checkDeviceLost(resetFenceRes, "Renderer::resetFences");
        if (m_gpuProfiler) {
            m_gpuProfiler->cancelFrame(m_currentFrame);
        }
        if (m_sceneBridge) {
            m_sceneBridge->discardPendingFrameUpdates();
        }
        if (m_giPipeline && !asyncCullSubmitted) {
            m_giPipeline->invalidateCullSlot(m_currentFrame);
        }
        m_inFlightPicks[m_currentFrame] = InFlightPickSlot{};
        SPDLOG_ERROR("Renderer: vkResetFences failed: {}", static_cast<int>(resetFenceRes));
        return false;
    }

    // Submit command buffer (with timeline semaphore synchronization when async compute ran)
    vk::Result submitRes = vk::Result::eSuccess;
    if (asyncCullSubmitted && m_asyncCompute) {
        const uint64_t graphicsSignalVal = m_asyncCompute->allocateNextTimelineValue();
        std::array<vk::Semaphore, 2> waitSemaphores = {m_imageAvailable[m_currentFrame],
                                                       m_asyncCompute->getTimelineSemaphore()};
        std::array<vk::PipelineStageFlags, 2> waitStages = {vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                                            vk::PipelineStageFlagBits::eDrawIndirect |
                                                                vk::PipelineStageFlagBits::eTransfer |
                                                                vk::PipelineStageFlagBits::eComputeShader};
        std::array<uint64_t, 2> waitValues = {0ull, asyncComputeSignalVal};

        std::array<vk::Semaphore, 2> signalSemaphores = {m_renderFinished[imageIndex],
                                                         m_asyncCompute->getTimelineSemaphore()};
        std::array<uint64_t, 2> signalValues = {0ull, graphicsSignalVal};

        vk::TimelineSemaphoreSubmitInfo timelineInfo{};
        timelineInfo.setWaitSemaphoreValueCount(static_cast<uint32_t>(waitValues.size()));
        timelineInfo.setPWaitSemaphoreValues(waitValues.data());
        timelineInfo.setSignalSemaphoreValueCount(static_cast<uint32_t>(signalValues.size()));
        timelineInfo.setPSignalSemaphoreValues(signalValues.data());

        vk::SubmitInfo submitInfo{};
        submitInfo.setPNext(&timelineInfo);
        submitInfo.setWaitSemaphoreCount(static_cast<uint32_t>(waitSemaphores.size()));
        submitInfo.setPWaitSemaphores(waitSemaphores.data());
        submitInfo.setPWaitDstStageMask(waitStages.data());
        submitInfo.setCommandBufferCount(1);
        submitInfo.setPCommandBuffers(&cmd);
        submitInfo.setSignalSemaphoreCount(static_cast<uint32_t>(signalSemaphores.size()));
        submitInfo.setPSignalSemaphores(signalSemaphores.data());

        submitRes = context.submitGraphicsQueue(1, &submitInfo, m_inFlightFences[m_currentFrame]);
        if (submitRes == vk::Result::eSuccess) {
            m_lastGraphicsTimelineVal = graphicsSignalVal;
        }
    } else {
        vk::Semaphore waitSemaphores[] = {m_imageAvailable[m_currentFrame]};
        vk::PipelineStageFlags waitStages[] = {vk::PipelineStageFlagBits::eColorAttachmentOutput};
        vk::Semaphore signalSemaphores[] = {m_renderFinished[imageIndex]};

        vk::SubmitInfo submitInfo{};
        submitInfo.setWaitSemaphoreCount(1);
        submitInfo.setPWaitSemaphores(waitSemaphores);
        submitInfo.setPWaitDstStageMask(waitStages);
        submitInfo.setCommandBufferCount(1);
        submitInfo.setPCommandBuffers(&cmd);
        submitInfo.setSignalSemaphoreCount(1);
        submitInfo.setPSignalSemaphores(signalSemaphores);

        submitRes = context.submitGraphicsQueue(1, &submitInfo, m_inFlightFences[m_currentFrame]);
        if (submitRes == vk::Result::eSuccess) {
            // Clear stale graphics timeline value across async-compute/wireframe transitions
            m_lastGraphicsTimelineVal = 0ull;
        }
    }

    if (submitRes != vk::Result::eSuccess) {
        if (m_gpuProfiler) {
            m_gpuProfiler->cancelFrame(m_currentFrame);
        }
        m_profilerSlotRecorded[m_currentFrame] = false;
        m_inFlightPicks[m_currentFrame] = InFlightPickSlot{};
        if (m_sceneBridge) {
            m_sceneBridge->discardPendingFrameUpdates();
        }
        if (m_giPipeline && !asyncCullSubmitted) {
            m_giPipeline->invalidateCullSlot(m_currentFrame);
        }
        SPDLOG_ERROR("Renderer: graphicsQueue.submit failed: {}", vk::to_string(submitRes));
        return false;
    }

    if (imageIndex < m_imagesInFlight.size()) {
        m_imagesInFlight[imageIndex] = m_inFlightFences[m_currentFrame];
    }

    // Commit staged scene CPU mirrors & revision watermarks strictly AFTER GPU submission succeeded!
    if (m_sceneBridge) {
        m_sceneBridge->commitPendingFrameUpdates();
    }

    if (m_gpuProfiler) {
        m_gpuProfiler->markFrameSubmitted(m_currentFrame);
        m_profilerSlotRecorded[m_currentFrame] = true;
    }

    // Present swapchain image (non-throwing C API)
    VkSwapchainKHR rawSwapchain = static_cast<VkSwapchainKHR>(swapchain.getSwapchain());
    VkSemaphore rawPresentWaitSem = static_cast<VkSemaphore>(m_renderFinished[imageIndex]);
    VkPresentInfoKHR rawPresentInfo{};
    rawPresentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    rawPresentInfo.waitSemaphoreCount = 1u;
    rawPresentInfo.pWaitSemaphores = &rawPresentWaitSem;
    rawPresentInfo.swapchainCount = 1u;
    rawPresentInfo.pSwapchains = &rawSwapchain;
    rawPresentInfo.pImageIndices = &imageIndex;

    const VkResult rawPresentRes = vkQueuePresentKHR(static_cast<VkQueue>(context.getPresentQueue()), &rawPresentInfo);
    const vk::Result presentRes = static_cast<vk::Result>(rawPresentRes);
    if (context.checkDeviceLost(rawPresentRes, "Renderer::presentKHR")) {
        return false;
    }
    if (presentRes == vk::Result::eErrorOutOfDateKHR || m_framebufferResized || context.getFramebufferResized()) {
        // Defer swapchain recreation to the start of the next render() so the freshly
        // rendered HDR/tonemap frame remains intact for readbacks and captures.
        m_framebufferResized = true;
    } else if (suboptimalAcquire || presentRes == vk::Result::eSuboptimalKHR) {
        // Only schedule recreation on eSuboptimalKHR when the surface extent actually
        // changed, avoiding an infinite per-frame recreate loop on unmapped X11 or
        // fractional-DPI Wayland/macOS surfaces.
        bool extentChanged = false;
        try {
            const vk::SurfaceCapabilitiesKHR caps =
                context.getPhysicalDevice().getSurfaceCapabilitiesKHR(context.getSurface());
            const vk::Extent2D cur = swapchain.getExtent();
            if (caps.currentExtent.width != 0xFFFFFFFFu &&
                (caps.currentExtent.width != cur.width || caps.currentExtent.height != cur.height)) {
                extentChanged = true;
            }
        } catch (const vk::SystemError&) {
            extentChanged = true;
        }
        if (extentChanged) {
            m_framebufferResized = true;
        }
    } else if (presentRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: presentKHR failed: {}", vk::to_string(presentRes));
    }

    m_currentFrame = (m_currentFrame + 1) % MAX_FRAMES_IN_FLIGHT;
    return !context.isDeviceLost();
}

void Renderer::cleanup(VulkanContext& context) {
    if (!m_initialized) {
        return;
    }

    vk::Device device = context.getDevice();
    context.waitIdleForShutdown();

    if (m_asyncCompute) {
        m_asyncCompute->cleanup(context);
        m_asyncCompute.reset();
    }
    if (m_gpuProfiler) {
        m_gpuProfiler->cleanup(context);
        m_gpuProfiler.reset();
    }
    m_profilerSlotRecorded.fill(false);
    m_lastGraphicsTimelineVal = 0ull;

    // Clean up SceneGpuBridge MaterialX pipelines BEFORE LumenGIPipeline destroys G-Buffer renderPass
    if (m_sceneBridge) {
        m_sceneBridge->clearMaterialGBufferPipelines(context);
    }
    if (m_giPipeline) {
        m_giPipeline->cleanup(context);
        m_giPipeline.reset();
    }
    if (m_sceneBridge) {
        m_sceneBridge->cleanup(context);
        m_sceneBridge.reset();
    }

    if (device) {
        for (auto& fence : m_inFlightFences) {
            if (fence) {
                device.destroyFence(fence);
            }
        }
        for (auto& sem : m_imageAvailable) {
            if (sem) {
                device.destroySemaphore(sem);
            }
        }
        destroySwapchainSyncObjects(device);

        if (!m_commandBuffers.empty() && context.getCommandPool()) {
            device.freeCommandBuffers(context.getCommandPool(), static_cast<uint32_t>(m_commandBuffers.size()),
                                      m_commandBuffers.data());
        }
    }

    m_inFlightFences.clear();
    m_imageAvailable.clear();
    m_commandBuffers.clear();

    destroyMeshBuffers(context);

    for (auto& ubo : m_frameUniformBuffers) {
        ubo.cleanup(context);
    }
    m_frameUniformBuffers.clear();
    m_descriptorSets.clear();

    if (device) {
        if (m_descriptorPool) {
            device.destroyDescriptorPool(m_descriptorPool);
        }
        if (m_descriptorSetLayout) {
            device.destroyDescriptorSetLayout(m_descriptorSetLayout);
        }
    }
    m_descriptorPool = vk::DescriptorPool();
    m_descriptorSetLayout = vk::DescriptorSetLayout();

    if (m_pipeline) {
        m_pipeline->cleanup(context);
        m_pipeline.reset();
    }
    if (m_wireframePipeline) {
        m_wireframePipeline->cleanup(context);
        m_wireframePipeline.reset();
    }
    if (m_vertexShader) {
        m_vertexShader->cleanup(context);
        m_vertexShader.reset();
    }
    if (m_fragmentShader) {
        m_fragmentShader->cleanup(context);
        m_fragmentShader.reset();
    }

    m_framebuffers.clear();
    m_renderPass = vk::RenderPass();

    m_selectionMaskWords.clear();
    m_wireframeMeshSelectionState.clear();
    m_pendingPointPicks.clear();
    m_pendingMarqueePicks.clear();
    m_inFlightPicks.fill(InFlightPickSlot{});
    m_uploadedSelectionRevision = UINT64_MAX;
    m_uploadedMappingRevision = UINT64_MAX;
    m_selectionHasAny = false;
    m_selectionMaskDirty = true;

    m_currentFrame = 0;
    m_pendingWidth = 0;
    m_pendingHeight = 0;
    m_sceneDirty = false;
    m_wireframeSceneDirty = false;
    m_rtModeDirty = false;
    m_descriptorsDirty = true;
    m_cullInstancesDirty = true;
    m_upscalerConfigDirty = false;
    m_hasPrevViewProj = false;
    m_framebufferResized = false;
    m_minimized = false;
    m_initialized = false;
    m_context = nullptr;
}

bool Renderer::createDescriptorResources(VulkanContext& context) {
    vk::Device device = context.getDevice();

    vk::DescriptorSetLayoutBinding uboBinding{};
    uboBinding.setBinding(0);
    uboBinding.setDescriptorType(vk::DescriptorType::eUniformBuffer);
    uboBinding.setDescriptorCount(1);
    uboBinding.setStageFlags(vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment);

    vk::DescriptorSetLayoutCreateInfo layoutInfo{};
    layoutInfo.setBindingCount(1);
    layoutInfo.setPBindings(&uboBinding);

    vk::Result res = device.createDescriptorSetLayout(&layoutInfo, nullptr, &m_descriptorSetLayout);
    if (res != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: createDescriptorSetLayout failed: {}", vk::to_string(res));
        return false;
    }

    vk::DescriptorPoolSize poolSize{};
    poolSize.setType(vk::DescriptorType::eUniformBuffer);
    poolSize.setDescriptorCount(MAX_FRAMES_IN_FLIGHT);

    vk::DescriptorPoolCreateInfo poolInfo{};
    poolInfo.setPoolSizeCount(1);
    poolInfo.setPPoolSizes(&poolSize);
    poolInfo.setMaxSets(MAX_FRAMES_IN_FLIGHT);

    res = device.createDescriptorPool(&poolInfo, nullptr, &m_descriptorPool);
    if (res != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: createDescriptorPool failed: {}", vk::to_string(res));
        return false;
    }

    std::vector<vk::DescriptorSetLayout> layouts(MAX_FRAMES_IN_FLIGHT, m_descriptorSetLayout);
    vk::DescriptorSetAllocateInfo allocInfo{};
    allocInfo.setDescriptorPool(m_descriptorPool);
    allocInfo.setDescriptorSetCount(MAX_FRAMES_IN_FLIGHT);
    allocInfo.setPSetLayouts(layouts.data());

    m_descriptorSets.resize(MAX_FRAMES_IN_FLIGHT);
    res = device.allocateDescriptorSets(&allocInfo, m_descriptorSets.data());
    if (res != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: allocateDescriptorSets failed: {}", vk::to_string(res));
        return false;
    }

    m_frameUniformBuffers.resize(MAX_FRAMES_IN_FLIGHT);
    for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; ++i) {
        if (!m_frameUniformBuffers[i].create(context, sizeof(FrameUniforms))) {
            SPDLOG_ERROR("Renderer: Failed to create frame UniformBuffer {}", i);
            return false;
        }

        vk::DescriptorBufferInfo bufferInfo{};
        bufferInfo.setBuffer(m_frameUniformBuffers[i].getBuffer());
        bufferInfo.setOffset(0);
        bufferInfo.setRange(sizeof(FrameUniforms));

        vk::WriteDescriptorSet write{};
        write.setDstSet(m_descriptorSets[i]);
        write.setDstBinding(0);
        write.setDstArrayElement(0);
        write.setDescriptorType(vk::DescriptorType::eUniformBuffer);
        write.setDescriptorCount(1);
        write.setPBufferInfo(&bufferInfo);

        device.updateDescriptorSets(1, &write, 0, nullptr);
    }

    return true;
}

bool Renderer::createCommandBuffers(VulkanContext& context) {
    vk::Device device = context.getDevice();
    m_commandBuffers.resize(MAX_FRAMES_IN_FLIGHT);

    vk::CommandBufferAllocateInfo allocInfo{};
    allocInfo.setCommandPool(context.getCommandPool());
    allocInfo.setLevel(vk::CommandBufferLevel::ePrimary);
    allocInfo.setCommandBufferCount(MAX_FRAMES_IN_FLIGHT);

    vk::Result result = device.allocateCommandBuffers(&allocInfo, m_commandBuffers.data());
    if (result != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: allocateCommandBuffers failed: {}", vk::to_string(result));
        m_commandBuffers.clear();
        return false;
    }

    return true;
}

bool Renderer::createSwapchainSyncObjects(VulkanContext& context) {
    vk::Device device = context.getDevice();
    uint32_t imageCount = context.getSwapchain().getImageCount();
    if (imageCount == 0) {
        return false;
    }

    destroySwapchainSyncObjects(device);

    m_renderFinished.assign(imageCount, vk::Semaphore());
    m_imagesInFlight.assign(imageCount, vk::Fence());

    vk::SemaphoreCreateInfo semaphoreInfo{};
    for (uint32_t i = 0; i < imageCount; ++i) {
        vk::Result res = device.createSemaphore(&semaphoreInfo, nullptr, &m_renderFinished[i]);
        if (res != vk::Result::eSuccess) {
            SPDLOG_ERROR("Renderer: Failed to create renderFinished semaphore {}: {}", i, vk::to_string(res));
            return false;
        }
    }
    return true;
}

void Renderer::destroySwapchainSyncObjects(vk::Device device) {
    if (device) {
        for (auto& sem : m_renderFinished) {
            if (sem) {
                device.destroySemaphore(sem);
            }
        }
    }
    m_renderFinished.clear();
    m_imagesInFlight.clear();
}

bool Renderer::createSyncObjects(VulkanContext& context) {
    vk::Device device = context.getDevice();

    m_imageAvailable.assign(MAX_FRAMES_IN_FLIGHT, vk::Semaphore());
    m_inFlightFences.assign(MAX_FRAMES_IN_FLIGHT, vk::Fence());

    vk::SemaphoreCreateInfo semaphoreInfo{};
    vk::FenceCreateInfo fenceInfo(vk::FenceCreateFlagBits::eSignaled);

    for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; ++i) {
        vk::Result r1 = device.createSemaphore(&semaphoreInfo, nullptr, &m_imageAvailable[i]);
        vk::Result r2 = device.createFence(&fenceInfo, nullptr, &m_inFlightFences[i]);
        if (r1 != vk::Result::eSuccess || r2 != vk::Result::eSuccess) {
            SPDLOG_ERROR("Renderer: Failed to create frame sync objects");
            return false;
        }
    }

    return createSwapchainSyncObjects(context);
}

bool Renderer::createPipeline(VulkanContext& context) {
    m_vertexShader = std::make_unique<Shader>();
    m_fragmentShader = std::make_unique<Shader>();

    bool vertLoaded = m_vertexShader->loadFromGLSL(context, "src/shaders/basic.vert", Shader::Stage::Vertex);
    if (!vertLoaded) {
        vertLoaded = m_vertexShader->loadFromSPIRV(context, "shaders/basic.vert.spv", Shader::Stage::Vertex);
    }
    if (!vertLoaded) {
        SPDLOG_ERROR("Renderer: Failed to load vertex shader (GLSL and SPIR-V both failed)");
        return false;
    }

    bool fragLoaded = m_fragmentShader->loadFromGLSL(context, "src/shaders/basic.frag", Shader::Stage::Fragment);
    if (!fragLoaded) {
        fragLoaded = m_fragmentShader->loadFromSPIRV(context, "shaders/basic.frag.spv", Shader::Stage::Fragment);
    }
    if (!fragLoaded) {
        SPDLOG_ERROR("Renderer: Failed to load fragment shader (GLSL and SPIR-V both failed)");
        return false;
    }

    vk::PushConstantRange pushConstantRange{};
    pushConstantRange.setStageFlags(vk::ShaderStageFlagBits::eVertex);
    pushConstantRange.setOffset(0);
    pushConstantRange.setSize(sizeof(DrawPushConstants));

    std::vector<vk::DescriptorSetLayout> setLayouts = {m_descriptorSetLayout};
    std::vector<vk::PushConstantRange> pushRanges = {pushConstantRange};

    m_pipeline = std::make_unique<VulkanPipeline>();
    if (!m_pipeline->attachVertexShader(context, *m_vertexShader) ||
        !m_pipeline->attachFragmentShader(context, *m_fragmentShader) ||
        !m_pipeline->createPipelineLayout(context, setLayouts, pushRanges)) {
        SPDLOG_ERROR("Renderer: Failed to configure fill pipeline layout");
        return false;
    }

    auto attribs = Vertex::getAttributeDescriptions();
    m_fillPipelineConfig = PipelineConfig{};
    m_fillPipelineConfig.renderPass = m_renderPass;
    m_fillPipelineConfig.extent = context.getSwapchain().getExtent();
    m_fillPipelineConfig.vertexBinding = Vertex::getBindingDescription();
    m_fillPipelineConfig.vertexAttributes.assign(attribs.begin(), attribs.end());
    m_fillPipelineConfig.polygonMode = vk::PolygonMode::eFill;

    if (!m_pipeline->createGraphicsPipeline(context, m_fillPipelineConfig)) {
        SPDLOG_ERROR("Renderer: Failed to create fill graphics pipeline");
        return false;
    }

    if (context.supportsFillModeNonSolid()) {
        m_wireframePipeline = std::make_unique<VulkanPipeline>();
        if (!m_wireframePipeline->attachVertexShader(context, *m_vertexShader) ||
            !m_wireframePipeline->attachFragmentShader(context, *m_fragmentShader) ||
            !m_wireframePipeline->createPipelineLayout(context, setLayouts, pushRanges)) {
            SPDLOG_WARN("Renderer: Failed to configure wireframe pipeline layout");
            m_wireframePipeline->cleanup(context);
            m_wireframePipeline.reset();
        } else {
            m_wireframePipelineConfig = m_fillPipelineConfig;
            m_wireframePipelineConfig.polygonMode = vk::PolygonMode::eLine;
            if (!m_wireframePipeline->createGraphicsPipeline(context, m_wireframePipelineConfig)) {
                SPDLOG_WARN("Renderer: Failed to create wireframe graphics pipeline");
                m_wireframePipeline->cleanup(context);
                m_wireframePipeline.reset();
            }
        }
    } else {
        SPDLOG_INFO("Renderer: GPU lacks fillModeNonSolid; wireframe mode will fall back to fill");
    }

    return true;
}

bool Renderer::recreateSwapchain(VulkanContext& context) {
    if (m_minimized) {
        return false;
    }

    uint32_t width = m_pendingWidth;
    uint32_t height = m_pendingHeight;

    if (GLFWwindow* window = context.getWindow()) {
        int fbW = 0;
        int fbH = 0;
        glfwGetFramebufferSize(window, &fbW, &fbH);
        width = static_cast<uint32_t>(std::max(0, fbW));
        height = static_cast<uint32_t>(std::max(0, fbH));
    }

    if (width == 0u || height == 0u) {
        m_minimized = true;
        return false;
    }
    if (context.isDeviceLost()) {
        return false;
    }

    context.waitIdle();
    if (context.isDeviceLost()) {
        return false;
    }
    if (m_sceneBridge) {
        m_sceneBridge->discardPendingFrameUpdates();
    }
    m_lastGraphicsTimelineVal = 0ull;

    for (uint32_t s = 0u; s < MAX_FRAMES_IN_FLIGHT; ++s) {
        collectCompletedPickSlot(context, s);
    }

    VulkanSwapchain& swapchain = context.getSwapchain();
    if (!swapchain.recreate(context, width, height)) {
        SPDLOG_ERROR("Renderer: Swapchain recreation failed ({}x{})", width, height);
        return false;
    }

    const vk::Extent2D newExtent = swapchain.getExtent();
    m_renderPass = swapchain.getRenderPass();
    m_framebuffers = swapchain.getFramebuffers();

    if (!createSwapchainSyncObjects(context)) {
        SPDLOG_ERROR("Renderer: Failed to recreate swapchain sync objects");
        return false;
    }

    m_fillPipelineConfig.renderPass = m_renderPass;
    m_fillPipelineConfig.extent = newExtent;
    if (m_pipeline && !m_pipeline->rebuildGraphicsPipeline(context, m_fillPipelineConfig)) {
        SPDLOG_ERROR("Renderer: Failed to rebuild fill pipeline after swapchain recreation");
        return false;
    }

    if (m_wireframePipeline) {
        m_wireframePipelineConfig.renderPass = m_renderPass;
        m_wireframePipelineConfig.extent = newExtent;
        if (!m_wireframePipeline->rebuildGraphicsPipeline(context, m_wireframePipelineConfig)) {
            SPDLOG_WARN("Renderer: Failed to rebuild wireframe pipeline after swapchain recreation");
        }
    }

    if (m_sceneBridge) {
        m_sceneBridge->clearMaterialGBufferPipelines(context);
    }

    if (m_giPipeline && m_giPipeline->isInitialized()) {
        if (!m_giPipeline->resize(context, m_renderPass, newExtent)) {
            SPDLOG_ERROR("Renderer: Failed to resize LumenGIPipeline");
            return false;
        }
        if (m_sceneBridge && m_sceneBridge->isInitialized()) {
            m_giPipeline->updateSceneDescriptors(context, *m_sceneBridge);
        }
    }

    if (m_swapchainRecreatedCallback) {
        m_swapchainRecreatedCallback(m_renderPass, swapchain.getMinImageCount(), swapchain.getImageCount());
    }

    if (m_camera) {
        m_camera->setViewportSize(newExtent.width, newExtent.height);
    }

    m_hasPrevViewProj = false;
    m_prevJitterUV = glm::vec2(0.0f);
    m_minimized = false;
    m_framebufferResized = false;
    context.setFramebufferResized(false);
    SPDLOG_INFO("Renderer: Recreated swapchain ({}x{}, {} images)", newExtent.width, newExtent.height,
                swapchain.getImageCount());
    return true;
}

void Renderer::updateFrameUniforms(VulkanContext& context, uint32_t frameIndex, float time) {
    FrameUniforms ubo{};

    vk::Extent2D extent = context.getSwapchain().getExtent();
    float aspect = (extent.height > 0) ? static_cast<float>(extent.width) / static_cast<float>(extent.height) : 1.0f;

    glm::vec3 cameraPos{2.0f, 2.0f, 2.0f};
    if (m_camera) {
        ubo.view = m_camera->getViewMatrix();
        ubo.proj = m_camera->getProjectionMatrix(aspect, m_cameraFovY, m_cameraNearClip, m_cameraFarClip);
        cameraPos = m_camera->getPosition();
    } else {
        ubo.view = glm::lookAt(cameraPos, glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        ubo.proj = glm::perspectiveRH_ZO(glm::radians(m_cameraFovY), aspect, m_cameraNearClip, m_cameraFarClip);
        ubo.proj[1][1] *= -1.0f;
    }

    ubo.cameraPosTime = glm::vec4(cameraPos, time);
    m_frameUniformBuffers[frameIndex].setData(context, &ubo, sizeof(FrameUniforms));
}

void Renderer::destroyMeshBuffers(VulkanContext& context) {
    for (auto& meshBuf : m_meshBuffers) {
        meshBuf.vertexBuffer.cleanup(context);
        meshBuf.indexBuffer.cleanup(context);
        meshBuf.valid = false;
    }
    m_meshBuffers.clear();
}

bool Renderer::createMeshBuffers(VulkanContext& context, const Scene* scene) {
    destroyMeshBuffers(context);

    if (!scene || scene->getMeshes().empty()) {
        return true;
    }

    const auto& meshes = scene->getMeshes();
    m_meshBuffers.resize(meshes.size());

    for (size_t meshIdx = 0; meshIdx < meshes.size(); ++meshIdx) {
        const auto& meshData = meshes[meshIdx];
        const auto& srcVertices = meshData.getVertices();
        const auto& srcIndices = meshData.getIndices();
        const auto& srcNormals = meshData.getNormals();
        const auto& srcColors = meshData.getColors();
        if (srcVertices.empty() || srcIndices.empty()) {
            m_meshBuffers[meshIdx].valid = false;
            continue;
        }

        std::vector<Vertex> vertices;
        vertices.reserve(srcVertices.size());

        for (size_t i = 0; i < srcVertices.size(); ++i) {
            Vertex v{};
            v.pos = srcVertices[i];
            v.color = (i < srcColors.size()) ? srcColors[i] : meshData.baseColor;
            v.normal = (i < srcNormals.size()) ? srcNormals[i] : glm::vec3(0.0f, 1.0f, 0.0f);
            vertices.push_back(v);
        }

        const vk::DeviceSize vertexSize = sizeof(Vertex) * vertices.size();
        const vk::DeviceSize indexSize = sizeof(uint32_t) * srcIndices.size();

        if (!m_meshBuffers[meshIdx].vertexBuffer.create(context, vertices.data(), vertexSize)) {
            SPDLOG_ERROR("Renderer: Failed to create VertexBuffer for mesh {}", meshIdx);
            m_meshBuffers[meshIdx].valid = false;
            continue;
        }

        if (!m_meshBuffers[meshIdx].indexBuffer.create(context, srcIndices.data(), indexSize,
                                                       static_cast<uint32_t>(srcIndices.size()))) {
            SPDLOG_ERROR("Renderer: Failed to create IndexBuffer for mesh {}", meshIdx);
            m_meshBuffers[meshIdx].vertexBuffer.cleanup(context);
            m_meshBuffers[meshIdx].valid = false;
            continue;
        }

        m_meshBuffers[meshIdx].valid = true;
    }

    return true;
}

} // namespace usd_vk
