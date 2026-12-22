#include "renderer.hpp"
#include "vulkan_context.hpp"
#include "vulkan_swapchain.hpp"
#include "vulkan_pipeline.hpp"
#include "shader.hpp"
#include "gi/scene_gpu_bridge.hpp"
#include "gi/lumen_gi_pipeline.hpp"
#include "scene/scene.hpp"
#include "camera/camera.hpp"
#include "ui/imgui_renderer.hpp"

#include <GLFW/glfw3.h>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <utility>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#elif defined(__APPLE__)
#  include <mach-o/dyld.h>
#endif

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

std::filesystem::path getRendererExePath() {
    std::error_code ec;
#if defined(_WIN32)
    std::vector<char> buf(MAX_PATH, '\0');
    DWORD len = GetModuleFileNameA(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    while (len > 0 && len == buf.size() && buf.size() < 32768) {
        buf.resize(buf.size() * 2, '\0');
        len = GetModuleFileNameA(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    }
    if (len > 0 && len < buf.size()) {
        return std::filesystem::path(std::string(buf.data(), len));
    }
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size > 0) {
        std::string buf(size, '\0');
        if (_NSGetExecutablePath(buf.data(), &size) == 0) {
            return std::filesystem::path(buf.c_str());
        }
    }
#elif defined(__linux__)
    const auto selfExe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !selfExe.empty()) {
        return selfExe;
    }
#endif
    return {};
}

bool isWatchedShaderExtension(const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".vert" || ext == ".frag" || ext == ".comp" || ext == ".glsl";
}

} // namespace

Renderer::Renderer() = default;

Renderer::~Renderer() = default;

Renderer::Renderer(Renderer&& other) noexcept
    : m_renderPass(std::exchange(other.m_renderPass, vk::RenderPass()))
    , m_framebuffers(std::move(other.m_framebuffers))
    , m_commandBuffers(std::move(other.m_commandBuffers))
    , m_imageAvailable(std::move(other.m_imageAvailable))
    , m_inFlightFences(std::move(other.m_inFlightFences))
    , m_renderFinished(std::move(other.m_renderFinished))
    , m_imagesInFlight(std::move(other.m_imagesInFlight))
    , m_descriptorSetLayout(std::exchange(other.m_descriptorSetLayout, vk::DescriptorSetLayout()))
    , m_descriptorPool(std::exchange(other.m_descriptorPool, vk::DescriptorPool()))
    , m_descriptorSets(std::move(other.m_descriptorSets))
    , m_frameUniformBuffers(std::move(other.m_frameUniformBuffers))
    , m_vertexShader(std::move(other.m_vertexShader))
    , m_fragmentShader(std::move(other.m_fragmentShader))
    , m_pipeline(std::move(other.m_pipeline))
    , m_wireframePipeline(std::move(other.m_wireframePipeline))
    , m_fillPipelineConfig(std::move(other.m_fillPipelineConfig))
    , m_wireframePipelineConfig(std::move(other.m_wireframePipelineConfig))
    , m_meshBuffers(std::move(other.m_meshBuffers))
    , m_sceneBridge(std::move(other.m_sceneBridge))
    , m_giPipeline(std::move(other.m_giPipeline))
    , m_gpuProfiler(std::move(other.m_gpuProfiler))
    , m_asyncCompute(std::move(other.m_asyncCompute))
    , m_profilerSlotRecorded(std::exchange(other.m_profilerSlotRecorded, {}))
    , m_lastGraphicsTimelineVal(std::exchange(other.m_lastGraphicsTimelineVal, 0ull))
    , m_giSettings(std::exchange(other.m_giSettings, usd_vk::LumenGISettings{}))
    , m_prevNonWireframeMode(std::exchange(other.m_prevNonWireframeMode, usd_vk::RenderMode::LumenGI))
    , m_upscalerConfig(std::exchange(other.m_upscalerConfig, UpscalerConfig{UpscalerBackend::None, 1.0f, 0.25f, true}))
    , m_gpuSkinningEnabled(std::exchange(other.m_gpuSkinningEnabled, false))
    , m_gpuCullingEnabled(std::exchange(other.m_gpuCullingEnabled, true))
    , m_gpuCullingOverridden(std::exchange(other.m_gpuCullingOverridden, false))
    , m_materialXLiveShadersEnabled(std::exchange(other.m_materialXLiveShadersEnabled, false))
    , m_volumetricsEnabled(std::exchange(other.m_volumetricsEnabled, true))
    , m_multithreadedRecording(std::exchange(other.m_multithreadedRecording, false))
    , m_asyncComputeEnabled(std::exchange(other.m_asyncComputeEnabled, false))
    , m_upscalerConfigDirty(std::exchange(other.m_upscalerConfigDirty, false))
    , m_cullInstancesDirty(std::exchange(other.m_cullInstancesDirty, true))
    , m_maxTextureDimension(std::exchange(other.m_maxTextureDimension, 0u))
    , m_textureVramBudgetBytes(std::exchange(other.m_textureVramBudgetBytes, 0ull))
    , m_convertExrAcesCgToLinearSrgb(std::exchange(other.m_convertExrAcesCgToLinearSrgb, false))
    , m_shaderHotReloadEnabled(std::exchange(other.m_shaderHotReloadEnabled, false))
    , m_shaderWatchSeeded(std::exchange(other.m_shaderWatchSeeded, false))
    , m_shaderWatchDir(std::move(other.m_shaderWatchDir))
    , m_lastHotReloadPoll(std::exchange(other.m_lastHotReloadPoll, {}))
    , m_shaderWriteTimes(std::move(other.m_shaderWriteTimes))
    , m_shaderReloadCount(std::exchange(other.m_shaderReloadCount, 0u))
    , m_lastShaderReloadStatus(std::move(other.m_lastShaderReloadStatus))
    , m_prevViewProj(std::exchange(other.m_prevViewProj, glm::mat4(1.0f)))
    , m_prevCameraPos(std::exchange(other.m_prevCameraPos, glm::vec3(0.0f)))
    , m_prevCameraForward(std::exchange(other.m_prevCameraForward, glm::vec3(0.0f, 0.0f, -1.0f)))
    , m_prevJitterUV(std::exchange(other.m_prevJitterUV, glm::vec2(0.0f)))
    , m_hasPrevViewProj(std::exchange(other.m_hasPrevViewProj, false))
    , m_cameraFovY(std::exchange(other.m_cameraFovY, 45.0f))
    , m_cameraNearClip(std::exchange(other.m_cameraNearClip, 0.05f))
    , m_cameraFarClip(std::exchange(other.m_cameraFarClip, 500.0f))
    , m_scene(std::exchange(other.m_scene, nullptr))
    , m_camera(std::exchange(other.m_camera, nullptr))
    , m_imguiRenderer(std::exchange(other.m_imguiRenderer, nullptr))
    , m_currentFrame(std::exchange(other.m_currentFrame, 0u))
    , m_pendingWidth(std::exchange(other.m_pendingWidth, 0u))
    , m_pendingHeight(std::exchange(other.m_pendingHeight, 0u))
    , m_initialized(std::exchange(other.m_initialized, false))
    , m_sceneDirty(std::exchange(other.m_sceneDirty, false))
    , m_wireframeSceneDirty(std::exchange(other.m_wireframeSceneDirty, false))
    , m_rtModeDirty(std::exchange(other.m_rtModeDirty, false))
    , m_descriptorsDirty(std::exchange(other.m_descriptorsDirty, true))
    , m_framebufferResized(std::exchange(other.m_framebufferResized, false))
    , m_minimized(std::exchange(other.m_minimized, false))
    , m_wireframeMode(std::exchange(other.m_wireframeMode, false))
{}

Renderer& Renderer::operator=(Renderer&& other) noexcept {
    if (this != &other) {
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
        m_upscalerConfig = std::exchange(other.m_upscalerConfig, UpscalerConfig{UpscalerBackend::None, 1.0f, 0.25f, true});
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
        m_imguiRenderer = std::exchange(other.m_imguiRenderer, nullptr);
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
    }
    return *this;
}

bool Renderer::initialize(VulkanContext& context) {
    if (m_initialized) {
        SPDLOG_WARN("Renderer: Already initialized");
        return true;
    }

    VulkanSwapchain& swapchain = context.getSwapchain();
    m_renderPass = swapchain.getRenderPass();
    m_framebuffers = swapchain.getFramebuffers();
    if (!m_renderPass || m_framebuffers.empty()) {
        SPDLOG_ERROR("Renderer: Swapchain render pass or framebuffers not ready");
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
        m_gpuCullingEnabled = context.supportsDrawIndirectCount() &&
                              context.supportsDrawIndirectFirstInstance();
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
    m_descriptorsDirty    = false;
    m_cullInstancesDirty  = true;
    m_upscalerConfigDirty = false;
    m_rtModeDirty         = false;
    m_hasPrevViewProj     = false;

    m_initialized = true;
    if (m_scene != nullptr) {
        m_sceneDirty = true;
        m_wireframeSceneDirty = true;
    }

    SPDLOG_INFO("Renderer: Initialized ({} frames in flight, {} swapchain images, RT={}, AsyncCompute={}, GpuCull={})",
                MAX_FRAMES_IN_FLIGHT,
                swapchain.getImageCount(),
                isRayTracingActive() ? "active" : "fallback",
                isUsingDedicatedComputeQueue() ? "dedicated" : "shared",
                isGpuCullingEnabled() ? "ON" : "OFF");
    return true;
}

void Renderer::setScene(const Scene* scene) {
    m_scene = scene;
    m_sceneDirty = true;
    m_wireframeSceneDirty = true;
    m_cullInstancesDirty = true;
    m_hasPrevViewProj = false;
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

void Renderer::setImGuiRenderer(ImGuiRenderer* imguiRenderer) {
    m_imguiRenderer = imguiRenderer;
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
    const bool modeChanged = (m_giSettings.renderMode != settings.renderMode) ||
                             (m_giSettings.enableSSGI != settings.enableSSGI) ||
                             (m_giSettings.enableSurfaceCache != settings.enableSurfaceCache) ||
                             (m_giSettings.enableDenoise != settings.enableDenoise);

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
    return m_sceneBridge &&
           m_sceneBridge->isRayTracingActive() &&
           !m_giSettings.forceDisableRT;
}

void Renderer::setGpuSkinningEnabled(bool enabled) {
    m_gpuSkinningEnabled = enabled;
    if (m_sceneBridge) {
        m_sceneBridge->setGpuSkinningEnabled(enabled);
    }
}

void Renderer::setGpuCullingEnabled(bool enabled) {
    m_gpuCullingOverridden = true;
    m_gpuCullingEnabled    = enabled;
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
    clamped.sharpness   = std::clamp(clamped.sharpness, 0.0f, 1.0f);
    m_upscalerConfig      = clamped;
    m_upscalerConfigDirty = true;
}

bool Renderer::isUpscalerActive() const {
    return m_giPipeline ? m_giPipeline->isUpscalerActive()
                        : (m_upscalerConfig.backend != UpscalerBackend::None);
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
    if (fs::path exe = getRendererExePath(); !exe.empty()) {
        fs::path d = exe.parent_path();
        for (int i = 0; i < 6 && !d.empty(); ++i) {
            roots.push_back(d);
            if (d == d.parent_path()) break;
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
    if (!forceImmediate && m_shaderWatchSeeded &&
        (now - m_lastHotReloadPoll) < std::chrono::milliseconds(250)) {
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
        if (ec) break;
        if (!entry.is_regular_file(ec) || ec) continue;
        const fs::path p = entry.path();
        if (!isWatchedShaderExtension(p)) continue;

        const auto wt = fs::last_write_time(p, ec);
        if (ec) continue;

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
        if (m_pipeline) {
            m_pipeline->rebuildGraphicsPipeline(context, m_fillPipelineConfig);
        }
        if (m_wireframePipeline) {
            m_wireframePipelineConfig.renderPass = m_renderPass;
            m_wireframePipelineConfig.extent = ext;
            m_wireframePipeline->rebuildGraphicsPipeline(context, m_wireframePipelineConfig);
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
        stats.rtActive = isRayTracingActive();
        stats.surfaceCacheCellSize = m_sceneBridge->getSurfaceCacheCellSize();
    }
    if (m_giPipeline) {
        stats.frameIndex = m_giPipeline->getAccumulatedFrameIndex();
    }
    return stats;
}

void Renderer::resetTemporalHistory() {
    if (m_giPipeline) {
        m_giPipeline->resetTemporalHistory();
    }
}

void Renderer::setCameraLens(float fovYDegrees, float nearClip, float farClip) {
    const float clampedFov = std::clamp(fovYDegrees, 10.0f, 150.0f);
    const float clampedNear = std::max(nearClip, 1e-4f);
    const float clampedFar = std::max(farClip, clampedNear + 1.0f);
    if (std::abs(m_cameraFovY - clampedFov) > 1e-3f ||
        std::abs(m_cameraNearClip - clampedNear) > 1e-5f ||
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

bool Renderer::captureLinearHDR(VulkanContext& context,
                                uint32_t& outWidth,
                                uint32_t& outHeight,
                                std::vector<float>& outRgbaFloat) const {
    if (!m_initialized || !m_giPipeline) {
        return false;
    }
    return m_giPipeline->captureLinearHDR(context, outWidth, outHeight, outRgbaFloat);
}

bool Renderer::captureTonemappedRGBA8(VulkanContext& context,
                                      uint32_t& outWidth,
                                      uint32_t& outHeight,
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

usd_vk::GpuFrameUniforms Renderer::buildGIFrameUniforms(vk::Extent2D renderExtent,
                                                        vk::Extent2D displayExtent,
                                                        float time,
                                                        glm::mat4& outUnjitteredViewProj) {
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
        ubo.view = glm::lookAt(
            cameraPos,
            glm::vec3(0.0f, 0.0f, 0.0f),
            glm::vec3(0.0f, 1.0f, 0.0f)
        );
        projUnjittered = glm::perspectiveRH_ZO(glm::radians(m_cameraFovY), aspect, m_cameraNearClip, m_cameraFarClip);
        projUnjittered[1][1] *= -1.0f;
    }

    const glm::mat4 unjitteredVP = projUnjittered * ubo.view;
    outUnjitteredViewProj = unjitteredVP;

    // Apply 16-phase Halton (2, 3) sub-pixel camera jitter ONLY when TemporalUpscaler is active
    ubo.proj = projUnjittered;
    glm::vec2 currJitterUV{0.0f, 0.0f};
    if (m_giPipeline && m_giPipeline->isUpscalerActive()) {
        const uint32_t frameIdx = m_giPipeline->getAccumulatedFrameIndex();
        const glm::vec2 jitterPx = TemporalUpscaler::computeJitterPixels(frameIdx);
        currJitterUV = glm::vec2(jitterPx.x / rw, jitterPx.y / rh);
        const glm::vec2 jitterNDC = TemporalUpscaler::computeJitterNDC(
            frameIdx, renderExtent.width, renderExtent.height);
        ubo.proj[2][0] += jitterNDC.x;
        ubo.proj[2][1] += jitterNDC.y;
    }

    ubo.invView  = glm::inverse(ubo.view);
    ubo.invProj  = glm::inverse(ubo.proj);
    ubo.viewProj = ubo.proj * ubo.view;

    glm::vec3 camFwd(-ubo.view[0][2], -ubo.view[1][2], -ubo.view[2][2]);
    const float fwdLen = glm::length(camFwd);
    camFwd = (fwdLen > 1e-6f) ? (camFwd / fwdLen) : glm::vec3(0.0f, 0.0f, -1.0f);

    // Scene-scaled camera-cut threshold prevents false history resets during normal large-scene camera orbits
    const float sceneExtent = m_sceneBridge ? std::max(m_sceneBridge->getSceneExtent(), 1.0f) : 5.0f;
    const float cutDist     = std::max(sceneExtent * 1.25f, 15.0f);
    const bool cameraCut = !m_hasPrevViewProj ||
                           (glm::length(cameraPos - m_prevCameraPos) > cutDist) ||
                           (glm::dot(camFwd, m_prevCameraForward) < 0.7071f);

    if (cameraCut) {
        ubo.prevViewProj  = unjitteredVP;
        m_prevJitterUV    = currJitterUV;
        m_hasPrevViewProj = true;
        if (m_giPipeline) {
            m_giPipeline->resetTemporalHistory();
        }
    } else {
        ubo.prevViewProj = m_prevViewProj;
    }

    ubo.jitterParams    = glm::vec4(currJitterUV, m_prevJitterUV);
    m_prevViewProj      = unjitteredVP;
    m_prevCameraPos     = cameraPos;
    m_prevCameraForward = camFwd;
    m_prevJitterUV      = currJitterUV;

    ubo.cameraPosTime  = glm::vec4(cameraPos, time);
    ubo.viewportParams = glm::vec4(rw, rh, 1.0f / rw, 1.0f / rh);

    if (m_sceneBridge) {
        const glm::vec3 center = m_sceneBridge->getSceneCenter();
        ubo.sceneCenterCell = glm::vec4(center, m_sceneBridge->getSurfaceCacheCellSize());
        ubo.counts = glm::uvec4(
            m_sceneBridge->getLightCount(),
            m_sceneBridge->getMaterialCount(),
            m_sceneBridge->getInstanceCount(),
            m_giPipeline ? m_giPipeline->getAccumulatedFrameIndex() : 0u
        );
    } else {
        ubo.sceneCenterCell = glm::vec4(0.0f, 0.0f, 0.0f, 0.075f);
        ubo.counts = glm::uvec4(0u, 0u, 0u, 0u);
    }

    float effectiveNormalBias = std::clamp(m_giSettings.normalBias, 0.0005f, 0.05f);
    if (m_sceneBridge && m_sceneBridge->getSceneExtent() < 0.5f) {
        effectiveNormalBias = std::min(
            effectiveNormalBias,
            std::max(m_sceneBridge->getSceneExtent() * 0.002f, 1e-5f));
    }

    ubo.giParams0 = glm::vec4(
        std::clamp(m_giSettings.giIntensity, 0.0f, 8.0f),
        std::clamp(m_giSettings.maxTraceDistance, 1.0f, 500.0f),
        std::clamp(m_giSettings.temporalBlendAlpha, 0.01f, 1.0f),
        effectiveNormalBias
    );
    ubo.giParams1 = glm::vec4(
        std::clamp(m_giSettings.exposure, 1e-5f, 1000.0f),
        static_cast<float>(std::clamp(m_giSettings.giBounceCount, 0u, 8u)),
        m_cameraNearClip,
        m_cameraFarClip
    );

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
    const uint32_t rsFixed  = static_cast<uint32_t>(std::lround(renderScale * 1024.0f));
    const uint32_t packedRaysAndScale =
        (std::clamp(m_giSettings.raysPerPixel, 1u, 8u) & 0xFFu) | ((rsFixed & 0xFFFFu) << 8u);

    ubo.flags = glm::uvec4(
        static_cast<uint32_t>(m_giSettings.renderMode),
        static_cast<uint32_t>(m_giSettings.debugView),
        bitFlags,
        packedRaysAndScale
    );

    return ubo;
}

void Renderer::render(VulkanContext& context, float time) {
    if (!m_initialized) {
        return;
    }

    vk::Device device = context.getDevice();
    VulkanSwapchain& swapchain = context.getSwapchain();

    if (m_minimized) {
        return;
    }

    if (m_framebufferResized || context.getFramebufferResized()) {
        if (!recreateSwapchain(context)) {
            return;
        }
    }

    // Apply pending upscaler configuration changes (may resize internal render targets)
    if (m_upscalerConfigDirty && m_giPipeline && m_giPipeline->isInitialized()) {
        if (!m_giPipeline->setUpscalerConfig(context, m_upscalerConfig)) {
            SPDLOG_ERROR("Renderer: Failed to apply upscaler configuration");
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
        m_sceneBridge->setRayTracingEnabled(context, !m_giSettings.forceDisableRT);
        m_rtModeDirty = false;
        m_descriptorsDirty = true;
        m_cullInstancesDirty = true;
        if (m_giPipeline) {
            m_giPipeline->resetTemporalHistory();
            m_giPipeline->requestClearSurfaceCache();
        }
    }

    // Synchronize OpenUSD Scene -> GPU SSBOs, Bindless Textures, MaterialX, Skinning, Volumes & BLAS/TLAS
    if (m_sceneBridge) {
        const auto syncFlags = m_sceneBridge->syncScene(context, m_scene);
        if (syncFlags.descriptorsDirty || syncFlags.bindlessTexturesDirty || m_descriptorsDirty) {
            if (m_giPipeline) {
                const bool rewriteBindless =
                    syncFlags.geometryRebuilt || syncFlags.bindlessTexturesDirty || m_descriptorsDirty;
                m_giPipeline->updateSceneDescriptors(context, *m_sceneBridge, rewriteBindless);
            }
            m_descriptorsDirty = false;
        }
        if (syncFlags.cullInstancesDirty || m_cullInstancesDirty) {
            if (m_giPipeline) {
                m_giPipeline->updateCullInstances(context, *m_sceneBridge);
            }
            m_cullInstancesDirty = false;
        }
        if (syncFlags.clearSurfaceCache && m_giPipeline) {
            m_giPipeline->requestClearSurfaceCache();
        }
        if (syncFlags.resetHistory && m_giPipeline) {
            m_giPipeline->resetTemporalHistory();
        }
        m_sceneDirty = false;
    }

    // Rebuild legacy VMA mesh buffers lazily when Wireframe mode is active
    if (m_wireframeMode &&
        (m_wireframeSceneDirty || (m_scene && m_meshBuffers.size() != m_scene->getMeshCount()))) {
        context.waitIdle();
        if (m_scene) {
            createMeshBuffers(context, m_scene);
        } else {
            destroyMeshBuffers(context);
        }
        m_wireframeSceneDirty = false;
    }

    // Wait for the previous frame using this frame-in-flight slot
    vk::Result waitRes = device.waitForFences(1, &m_inFlightFences[m_currentFrame], VK_TRUE, UINT64_MAX);
    if (waitRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: waitForFences failed: {}", vk::to_string(waitRes));
        return;
    }

    // Collect completed GPU profiler timestamps & cull count readback for this completed frame slot (0 stalls!)
    if (m_gpuProfiler && m_profilerSlotRecorded[m_currentFrame]) {
        m_gpuProfiler->collectResults(device, m_currentFrame, nullptr, /*waitForResults=*/true);
        m_profilerSlotRecorded[m_currentFrame] = false;
    }
    if (m_giPipeline && m_giPipeline->isInitialized()) {
        m_giPipeline->collectCompletedCullStats(context, m_currentFrame);
    }

    // Acquire next swapchain image
    uint32_t imageIndex = 0;
    vk::Result acquireRes = swapchain.acquireNextImage(
        context, m_imageAvailable[m_currentFrame], imageIndex, UINT64_MAX
    );

    if (acquireRes == vk::Result::eErrorOutOfDateKHR) {
        SPDLOG_DEBUG("Renderer: acquireNextImageKHR returned eErrorOutOfDateKHR; recreating swapchain");
        recreateSwapchain(context);
        return;
    }
    const bool suboptimalAcquire = (acquireRes == vk::Result::eSuboptimalKHR);
    if (acquireRes != vk::Result::eSuccess && !suboptimalAcquire) {
        SPDLOG_ERROR("Renderer: acquireNextImageKHR failed: {}", vk::to_string(acquireRes));
        return;
    }

    if (imageIndex < m_imagesInFlight.size() && m_imagesInFlight[imageIndex]) {
        vk::Result imgWait = device.waitForFences(1, &m_imagesInFlight[imageIndex], VK_TRUE, UINT64_MAX);
        if (imgWait != vk::Result::eSuccess) {
            SPDLOG_ERROR("Renderer: waitForFences (image-in-flight) failed: {}", vk::to_string(imgWait));
            return;
        }
    }
    if (imageIndex < m_imagesInFlight.size()) {
        m_imagesInFlight[imageIndex] = m_inFlightFences[m_currentFrame];
    }

    vk::Result resetRes = device.resetFences(1, &m_inFlightFences[m_currentFrame]);
    if (resetRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: resetFences failed: {}", vk::to_string(resetRes));
        return;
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
            asyncComputeSignalVal = m_asyncCompute->submitCompute(
                m_currentFrame,
                m_lastGraphicsTimelineVal,
                vk::PipelineStageFlagBits::eTransfer | vk::PipelineStageFlagBits::eComputeShader);
            asyncCullSubmitted = (asyncComputeSignalVal > 0ull);
        }
    }

    // Record graphics command buffer for this frame-in-flight
    vk::CommandBuffer cmd = m_commandBuffers[m_currentFrame];
    cmd.reset({});

    vk::CommandBufferBeginInfo beginInfo{};
    beginInfo.setFlags(vk::CommandBufferUsageFlagBits::eOneTimeSubmit);
    vk::Result beginRes = cmd.begin(&beginInfo);
    if (beginRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: commandBuffer.begin failed: {}", vk::to_string(beginRes));
        return;
    }

    m_profilerSlotRecorded[m_currentFrame] = false;
    if (m_gpuProfiler) {
        m_gpuProfiler->beginFrame(cmd, m_currentFrame);
    }

    if (useGIPipeline) {
        m_giPipeline->recordPreSwapchainPasses(
            cmd, context, m_currentFrame, *m_sceneBridge, giUbo, unjitteredViewProj,
            m_giSettings, m_gpuProfiler.get(), asyncCullSubmitted
        );
    }

    // Begin Swapchain Render Pass (Tonemap composite OR Wireframe + Dear ImGui overlay)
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
    } else {
        VulkanPipeline* activePipeline =
            (m_wireframeMode && m_wireframePipeline && m_wireframePipeline->getPipeline())
                ? m_wireframePipeline.get()
                : m_pipeline.get();

        if (activePipeline && activePipeline->getPipeline()) {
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

            cmd.bindDescriptorSets(
                vk::PipelineBindPoint::eGraphics,
                activePipeline->getPipelineLayout(),
                0,
                1,
                &m_descriptorSets[m_currentFrame],
                0,
                nullptr
            );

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

                    cmd.pushConstants(
                        activePipeline->getPipelineLayout(),
                        vk::ShaderStageFlagBits::eVertex,
                        0,
                        sizeof(DrawPushConstants),
                        &push
                    );

                    cmd.drawIndexed(meshBuf.indexBuffer.getIndexCount(), 1, 0, 0, 0);
                }
            }
        }
    }

    // Record ImGui overlay inside the shared swapchain render pass
    if (m_imguiRenderer) {
        if (m_gpuProfiler) m_gpuProfiler->beginScope(cmd, m_currentFrame, "ImGui");
        m_imguiRenderer->renderDrawData(cmd, nullptr);
        if (m_gpuProfiler) m_gpuProfiler->endScope(cmd, m_currentFrame, "ImGui");
    }

    cmd.endRenderPass();
    cmd.end();

    // Submit command buffer (with timeline semaphore synchronization when async compute ran)
    vk::Result submitRes = vk::Result::eSuccess;
    if (asyncCullSubmitted && m_asyncCompute) {
        const uint64_t graphicsSignalVal = m_asyncCompute->allocateNextTimelineValue();
        std::array<vk::Semaphore, 2> waitSemaphores = {
            m_imageAvailable[m_currentFrame],
            m_asyncCompute->getTimelineSemaphore()
        };
        std::array<vk::PipelineStageFlags, 2> waitStages = {
            vk::PipelineStageFlagBits::eColorAttachmentOutput,
            vk::PipelineStageFlagBits::eDrawIndirect |
                vk::PipelineStageFlagBits::eTransfer |
                vk::PipelineStageFlagBits::eComputeShader
        };
        std::array<uint64_t, 2> waitValues = {0ull, asyncComputeSignalVal};

        std::array<vk::Semaphore, 2> signalSemaphores = {
            m_renderFinished[imageIndex],
            m_asyncCompute->getTimelineSemaphore()
        };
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

        submitRes = context.getGraphicsQueue().submit(1, &submitInfo, m_inFlightFences[m_currentFrame]);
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

        submitRes = context.getGraphicsQueue().submit(1, &submitInfo, m_inFlightFences[m_currentFrame]);
    }

    if (submitRes != vk::Result::eSuccess) {
        if (m_gpuProfiler) {
            m_gpuProfiler->cancelFrame(m_currentFrame);
        }
        m_profilerSlotRecorded[m_currentFrame] = false;
        SPDLOG_ERROR("Renderer: graphicsQueue.submit failed: {}", vk::to_string(submitRes));
        return;
    }

    if (m_gpuProfiler) {
        m_gpuProfiler->markFrameSubmitted(m_currentFrame);
        m_profilerSlotRecorded[m_currentFrame] = true;
    }

    // Present swapchain image
    vk::SwapchainKHR swapchainHandle = swapchain.getSwapchain();
    vk::Semaphore presentWaitSem     = m_renderFinished[imageIndex];
    vk::PresentInfoKHR presentInfo{};
    presentInfo.setWaitSemaphoreCount(1);
    presentInfo.setPWaitSemaphores(&presentWaitSem);
    presentInfo.setSwapchainCount(1);
    presentInfo.setPSwapchains(&swapchainHandle);
    presentInfo.setPImageIndices(&imageIndex);

    vk::Result presentRes = context.getPresentQueue().presentKHR(&presentInfo);
    if (presentRes == vk::Result::eErrorOutOfDateKHR ||
        m_framebufferResized ||
        context.getFramebufferResized()) {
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
}

void Renderer::cleanup(VulkanContext& context) {
    if (!m_initialized) {
        return;
    }

    vk::Device device = context.getDevice();
    context.waitIdle();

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
            device.freeCommandBuffers(
                context.getCommandPool(),
                static_cast<uint32_t>(m_commandBuffers.size()),
                m_commandBuffers.data()
            );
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
            SPDLOG_ERROR("Renderer: Failed to create renderFinished semaphore {}: {}",
                         i, vk::to_string(res));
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

    context.waitIdle();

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

    if (m_imguiRenderer) {
        m_imguiRenderer->onSwapchainRecreated(
            m_renderPass,
            swapchain.getMinImageCount(),
            swapchain.getImageCount()
        );
    }

    if (m_camera) {
        m_camera->setViewportSize(newExtent.width, newExtent.height);
    }

    m_hasPrevViewProj = false;
    m_prevJitterUV    = glm::vec2(0.0f);
    m_minimized = false;
    m_framebufferResized = false;
    context.setFramebufferResized(false);
    SPDLOG_INFO("Renderer: Recreated swapchain ({}x{}, {} images)",
                newExtent.width, newExtent.height, swapchain.getImageCount());
    return true;
}

void Renderer::updateFrameUniforms(VulkanContext& context, uint32_t frameIndex, float time) {
    FrameUniforms ubo{};

    vk::Extent2D extent = context.getSwapchain().getExtent();
    float aspect = (extent.height > 0)
                       ? static_cast<float>(extent.width) / static_cast<float>(extent.height)
                       : 1.0f;

    glm::vec3 cameraPos{2.0f, 2.0f, 2.0f};
    if (m_camera) {
        ubo.view = m_camera->getViewMatrix();
        ubo.proj = m_camera->getProjectionMatrix(aspect, m_cameraFovY, m_cameraNearClip, m_cameraFarClip);
        cameraPos = m_camera->getPosition();
    } else {
        ubo.view = glm::lookAt(
            cameraPos,
            glm::vec3(0.0f, 0.0f, 0.0f),
            glm::vec3(0.0f, 1.0f, 0.0f)
        );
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
        if (meshData.vertices.empty() || meshData.indices.empty()) {
            m_meshBuffers[meshIdx].valid = false;
            continue;
        }

        std::vector<Vertex> vertices;
        vertices.reserve(meshData.vertices.size());

        for (size_t i = 0; i < meshData.vertices.size(); ++i) {
            Vertex v{};
            v.pos = meshData.vertices[i];
            v.color = (i < meshData.colors.size()) ? meshData.colors[i] : meshData.baseColor;
            v.normal = (i < meshData.normals.size()) ? meshData.normals[i] : glm::vec3(0.0f, 1.0f, 0.0f);
            vertices.push_back(v);
        }

        const vk::DeviceSize vertexSize = sizeof(Vertex) * vertices.size();
        const vk::DeviceSize indexSize = sizeof(uint32_t) * meshData.indices.size();

        if (!m_meshBuffers[meshIdx].vertexBuffer.create(context, vertices.data(), vertexSize)) {
            SPDLOG_ERROR("Renderer: Failed to create VertexBuffer for mesh {}", meshIdx);
            m_meshBuffers[meshIdx].valid = false;
            continue;
        }

        if (!m_meshBuffers[meshIdx].indexBuffer.create(
                context, meshData.indices.data(), indexSize,
                static_cast<uint32_t>(meshData.indices.size()))) {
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
