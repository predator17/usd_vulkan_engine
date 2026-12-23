#pragma once

#include <GLFW/glfw3.h>

#include "animation/player.hpp"
#include "core/bounds.hpp"
#include "render/gi/gi_types.hpp"
#include "render/gi/temporal_upscaler.hpp"
#include "scene/scene.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace usd_vk {

class VulkanContext;
class Renderer;
class Scene;
class Camera;
class ImGuiContext;
class ImGuiRenderer;
class ImGuiUI;

/**
 * @brief Active viewport mouse navigation mode (Autodesk Maya standard).
 */
enum class ViewportDragMode {
    None = 0,
    Tumble, // Alt+LMB or LMB: orbit around target
    Track,  // Alt+MMB or MMB: 1:1 screen-space pan
    Dolly   // Alt+RMB or RMB: exponential zoom along view ray
};

/**
 * @brief Main application class for USD Vulkan Engine.
 *
 * Manages GLFW window lifecycle, real-time dynamic resize adaptation,
 * Autodesk Maya viewport navigation, Vulkan context/renderer ownership,
 * authored USD camera selection, AnimationPlayer playback clock,
 * Dear ImGui panels, deterministic input injection, headless capture, and shutdown.
 */
class Application {
public:
    Application();
    ~Application();

    // Non-copyable, non-movable
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;
    Application(Application&&) = delete;
    Application& operator=(Application&&) = delete;

    /**
     * @brief Initialize window, Vulkan context, renderer, scene, camera, and UI.
     */
    bool initialize(const std::string& windowTitle,
                    int width,
                    int height,
                    bool enableValidationLayers = true,
                    bool headless = false);

    /**
     * @brief Explicitly shut down all subsystems in deterministic reverse dependency order.
     */
    void shutdown();

    /**
     * @brief Load a USD / MaterialX scene from file.
     */
    bool loadScene(const std::string& filePath);
    bool loadScene(const std::string& filePath, const SceneLoadOptions& options);

    void setSceneLoadOptions(const SceneLoadOptions& options) { m_sceneLoadOptions = options; }
    const SceneLoadOptions& getSceneLoadOptions() const { return m_sceneLoadOptions; }

    /**
     * @brief Run the main render loop.
     */
    void run();

    /**
     * @brief Render a single deterministic frame (polls events, updates animation/UI, renders).
     * @param fixedDeltaTime Optional fixed timestep in seconds (>0 overrides wall clock).
     * @return false if shutdown was requested or application is not initialized; true otherwise
     *         (including when skipped cleanly due to a minimized 0x0 framebuffer).
     */
    bool stepSingleFrame(float fixedDeltaTime = 0.0f);

    /**
     * @brief Request application shutdown (thread-safe & async-signal-safe).
     */
    void requestShutdown() noexcept { m_running.store(false, std::memory_order_relaxed); }

    /**
     * @brief Async-signal-safe global shutdown trigger for POSIX/Win32 signal handlers.
     */
    static void requestGlobalShutdown() noexcept {
        s_globalShutdownRequested.store(true, std::memory_order_relaxed);
    }

    static bool isGlobalShutdownRequested() noexcept {
        return s_globalShutdownRequested.load(std::memory_order_relaxed);
    }

    static void clearGlobalShutdown() noexcept {
        s_globalShutdownRequested.store(false, std::memory_order_relaxed);
    }

    bool isRunning() const noexcept { return m_running.load(std::memory_order_relaxed); }
    bool isInitialized() const noexcept { return m_initialized; }

    // Subsystem accessors
    GLFWwindow* getWindow() const { return m_window; }
    VulkanContext* getContext() const { return m_context.get(); }
    VulkanContext* getVulkanContext() const { return m_context.get(); }
    Renderer* getRenderer() const { return m_renderer.get(); }
    Scene* getScene() const { return m_scene.get(); }
    Camera* getCamera() const { return m_camera.get(); }
    ImGuiUI* getUI() const { return m_imguiUI.get(); }
    ImGuiContext* getImGuiContext() const { return m_imguiContext.get(); }
    ImGuiRenderer* getImGuiRenderer() const { return m_imguiRenderer.get(); }
    AnimationPlayer& getAnimationPlayer() { return m_animPlayer; }
    const AnimationPlayer& getAnimationPlayer() const { return m_animPlayer; }

    int getWindowWidth() const { return m_windowWidth; }
    int getWindowHeight() const { return m_windowHeight; }
    uint64_t getRenderedFrameCount() const { return m_renderedFrames; }

    // Frame cap (0 = unlimited; useful for automated/headless runs)
    void setMaxFrames(uint64_t maxFrames) { m_maxFrames = maxFrames; }
    uint64_t getMaxFrames() const { return m_maxFrames; }

    // Headless / CLI Capture Outputs & Initial UI Layout
    void setScreenshotPath(const std::filesystem::path& path) { m_screenshotPath = path; }
    void setScreenshotUiPath(const std::filesystem::path& path) { m_screenshotUiPath = path; }
    void setExrOutputPath(const std::filesystem::path& path) { m_exrOutputPath = path; }
    void setIniPersistenceEnabled(bool enabled) { m_iniPersistenceEnabled = enabled; }
    void setInitialUiPanels(bool stats, bool gi, bool outliner, bool skeleton, bool profiler);
    void setSelectedPrimPath(const std::string& primPath);
    [[nodiscard]] const std::string& getSelectedPrimPath() const noexcept { return m_selectedPrimPath; }

    // Render / GI / Wave 2 GPU / Camera Configuration (callable before or after initialize/loadScene)
    void setRenderMode(RenderMode mode);
    void setDebugView(DebugView view);
    void setTonemapMode(TonemapMode mode);
    void setForceDisableRT(bool disable);
    void setExposure(float exposure);
    void setUpscalerConfig(const UpscalerConfig& config);
    const UpscalerConfig& getUpscalerConfig() const { return m_upscalerConfig; }
    void setGpuSkinningEnabled(bool enabled);
    bool isGpuSkinningEnabled() const { return m_gpuSkinningEnabled; }
    void setGpuCullingEnabled(bool enabled);
    bool isGpuCullingEnabled() const { return m_gpuCullingEnabled; }
    void setMaterialXLiveShadersEnabled(bool enabled);
    bool isMaterialXLiveShadersEnabled() const { return m_mtlxLiveShadersEnabled; }
    void setVolumetricsEnabled(bool enabled);
    bool isVolumetricsEnabled() const { return m_volumetricsEnabled; }
    void setAsyncComputeEnabled(bool enabled);
    bool isAsyncComputeEnabled() const { return m_asyncComputeEnabled; }
    void setMultithreadedRecording(bool enabled);
    bool isMultithreadedRecording() const { return m_mtRecordingEnabled; }
    void setShaderHotReloadEnabled(bool enabled);
    bool isShaderHotReloadEnabled() const { return m_shaderHotReloadEnabled; }

    // Texture Residency & OpenEXR Scalability Controls
    void setMaxTextureDimension(uint32_t maxDim);
    uint32_t getMaxTextureDimension() const { return m_maxTextureDimension; }
    void setTextureVramBudgetBytes(uint64_t bytes);
    uint64_t getTextureVramBudgetBytes() const { return m_textureVramBudgetBytes; }
    void setConvertExrAcesCgToLinearSrgb(bool enabled);
    bool getConvertExrAcesCgToLinearSrgb() const { return m_convertExrAcesCgToLinearSrgb; }

    void setRequestedCameraIndex(int index);
    void setRequestedCameraName(const std::string& pathOrName);
    bool selectSceneCamera(int index);
    bool selectSceneCameraByPathOrName(const std::string& pathOrName);
    void frameBounds(const Bounds& bounds);
    void frameSceneBounds();
    void resetCameraToSceneDefault();

    /**
     * @brief Log concise scene + VRAM + frame-time + validation diagnostics line.
     */
    void logDiagnosticsSummary() const;
    double getAverageFrameTimeMs() const { return m_avgFrameTimeMs; }

    // Timing
    float getDeltaTime() const { return m_deltaTime; }
    float getElapsedTime() const { return m_elapsedTime; }

    /**
     * @brief Single coherent animation time in seconds backed by usd_vk::AnimationPlayer.
     */
    double getCurrentTime() const;

    // Animation controls (unified onto usd_vk::AnimationPlayer)
    void setPlaybackSpeed(float speed);
    float getPlaybackSpeed() const { return static_cast<float>(m_animPlayer.getSpeed()); }

    void setLoop(bool loop) { m_animPlayer.setLooping(loop); }
    bool isLoop() const { return m_animPlayer.isLooping(); }

    void setPlaying(bool playing);
    bool isPlaying() const { return m_animPlayer.isPlaying(); }

    void togglePlayback();
    void seekFrame(double frame);
    void stepFrames(int delta);
    void previousFrame();
    void nextFrame();

    // UI helpers
    void openFileDialog();
    void setWireframeMode(bool enabled);

    // Input & window event handlers (called from GLFW callbacks)
    void handleFramebufferResize(uint32_t width, uint32_t height);
    void handleWindowRefresh();
    void handleKey(int key, int scancode, int action, int mods);
    void handleMouseButton(int button, int action, int mods);
    void handleMouseMotion(double xpos, double ypos);
    void handleMouseScroll(double yoffset);
    void handleCursorEnter(bool entered);
    void syncCursorPositionFromWindow();
    void clearMouseDragState();

    bool isMouseDragging() const {
        return m_mouseLeftPressed || m_mouseMiddlePressed || m_mouseRightPressed;
    }
    ViewportDragMode getActiveDragMode() const { return m_activeDragMode; }

    // Deterministic input-injection helpers for automated GUI & viewport testing
    void setInputLockedForTesting(bool locked);
    [[nodiscard]] bool isInputLockedForTesting() const noexcept { return m_inputLockedForTesting; }
    void simulateMouseButton(int button, int action, int mods = 0);
    void simulateCursorPos(double xpos, double ypos);
    void simulateScroll(double xoffset, double yoffset);
    void simulateScroll(double yoffset);
    void simulateKey(int key, int action, int mods = 0, int scancode = 0);
    void simulateChar(uint32_t codepoint);
    void simulateTextInput(std::string_view utf8);
    void simulateWindowFocus(bool focused);
    void simulateCursorEnter(bool entered);
    void simulateFramebufferResize(uint32_t width, uint32_t height);

private:
    bool createWindow(const std::string& title, int width, int height, bool headless);
    void destroyWindow();
    void mainLoop();
    bool renderFrameInternal(float fixedDeltaTime, bool pollEvents, bool* outSkippedMinimized = nullptr);
    void setupUICallbacks();
    void onVariantSelected(const std::string& primPath,
                           const std::string& variantSet,
                           const std::string& variantName);
    void refreshSceneUIState();
    void pushTelemetryToUI();
    void updateActiveDragMode();
    float getViewportHeightForTrack() const;

    static_assert(std::atomic<bool>::is_always_lock_free,
                  "std::atomic<bool> must be lock-free for async-signal-safe shutdown");
    static std::atomic<bool> s_globalShutdownRequested;

    std::unique_ptr<VulkanContext> m_context;
    std::unique_ptr<Renderer> m_renderer;
    std::unique_ptr<Scene> m_scene;
    std::unique_ptr<Camera> m_camera;

    // ImGui components
    std::unique_ptr<ImGuiContext> m_imguiContext;
    std::unique_ptr<ImGuiRenderer> m_imguiRenderer;
    std::unique_ptr<ImGuiUI> m_imguiUI;

    GLFWwindow* m_window = nullptr;
    bool m_glfwInitialized = false;
    bool m_headless = false;
    bool m_iniPersistenceEnabled = true;
    int m_windowWidth = 1280;
    int m_windowHeight = 720;

    std::atomic<bool> m_running{false};
    bool m_initialized = false;
    bool m_inFrameRender = false;
    bool m_simulatedMinimized = false;
    bool m_inputLockedForTesting = false;

    // Initial floating panel overrides (--ui-panels)
    bool m_uiPanelsCustomized = false;
    bool m_initialShowStats = true;
    bool m_initialShowGI = false;
    bool m_initialShowOutliner = false;
    bool m_initialShowSkeleton = false;
    bool m_initialShowProfiler = false;
    std::string m_initialSelectedPrimPath;

    // Pending / active GI, Wave 2 GPU settings & camera selection
    LumenGISettings m_initialGISettings{};
    UpscalerConfig  m_upscalerConfig{UpscalerBackend::None, 1.0f, 0.25f, true};
    bool            m_gpuSkinningEnabled     = false;
    bool            m_gpuCullingEnabled      = true;
    bool            m_gpuCullingOverridden   = false;
    bool            m_mtlxLiveShadersEnabled = false;
    bool            m_volumetricsEnabled     = true;
    bool            m_asyncComputeEnabled    = false;
    bool            m_mtRecordingEnabled     = false;
    bool            m_shaderHotReloadEnabled = false;
    SceneLoadOptions m_sceneLoadOptions{};
    uint32_t        m_maxTextureDimension          = 0u;
    uint64_t        m_textureVramBudgetBytes       = 0ull;
    bool            m_convertExrAcesCgToLinearSrgb = false;
    int             m_requestedCameraIndex   = 0;
    std::string     m_requestedCameraName;
    int             m_activeCameraIndex      = -1;
    bool            m_cameraHasAuthoredUp    = false;
    std::string     m_selectedPrimPath;

    // Output capture paths
    std::filesystem::path m_screenshotPath;
    std::filesystem::path m_screenshotUiPath;
    std::filesystem::path m_exrOutputPath;

    // Timing & unified AnimationPlayer playback clock
    float m_deltaTime = 0.0f;
    float m_elapsedTime = 0.0f;
    double m_lastFrameTime = 0.0;
    double m_firstFrameTimeMs = 0.0;
    double m_avgFrameTimeMs = 0.0;
    double m_lastAppliedTimeCode = 0.0;
    bool   m_hasAppliedTimeCode = false;
    AnimationPlayer m_animPlayer{0.0, 100.0, 24.0};

    uint64_t m_maxFrames = 0;
    uint64_t m_renderedFrames = 0;

    // Maya viewport mouse drag state (Tumble / Track / Dolly)
    bool m_mouseLeftPressed = false;
    bool m_mouseMiddlePressed = false;
    bool m_mouseRightPressed = false;
    ViewportDragMode m_activeDragMode = ViewportDragMode::None;
    bool m_hasLastMousePos = false;
    double m_lastMouseX = 0.0;
    double m_lastMouseY = 0.0;
};

// Global application pointer (kept for backward compatibility; callbacks prefer glfwGetWindowUserPointer)
extern Application* g_application;

} // namespace usd_vk
