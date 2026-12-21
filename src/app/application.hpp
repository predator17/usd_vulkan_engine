#pragma once

#include <GLFW/glfw3.h>
#include <spdlog/spdlog.h>

#include "render/gi/gi_types.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

class VulkanContext;
class Renderer;
class Scene;
class Camera;

namespace usd_vk {
class ImGuiContext;
class ImGuiRenderer;
class ImGuiUI;
} // namespace usd_vk

/**
 * @brief Main application class for USD Vulkan Engine.
 *
 * Manages GLFW window lifecycle, Vulkan context/renderer ownership,
 * authored USD camera selection, Dear ImGui integration, input handling,
 * headless screenshot/EXR capture, and deterministic shutdown.
 */
class Application {
public:
    Application();
    ~Application();

    // Non-copyable
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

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

    /**
     * @brief Run the main render loop.
     */
    void run();

    /**
     * @brief Request application shutdown (thread-safe & async-signal-safe).
     */
    void requestShutdown() noexcept { m_running.store(false, std::memory_order_relaxed); }

    /**
     * @brief Async-signal-safe global shutdown trigger for POSIX signal handlers.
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

    GLFWwindow* getWindow() const { return m_window; }
    VulkanContext* getContext() const { return m_context.get(); }
    Renderer* getRenderer() const { return m_renderer.get(); }
    Scene* getScene() const { return m_scene.get(); }
    Camera* getCamera() const { return m_camera.get(); }

    // Frame cap (0 = unlimited; useful for automated/headless runs)
    void setMaxFrames(uint64_t maxFrames) { m_maxFrames = maxFrames; }
    uint64_t getMaxFrames() const { return m_maxFrames; }

    // Headless / CLI Capture Outputs
    void setScreenshotPath(const std::filesystem::path& path) { m_screenshotPath = path; }
    void setExrOutputPath(const std::filesystem::path& path) { m_exrOutputPath = path; }

    // Render / GI / Camera Configuration (callable before or after initialize/loadScene)
    void setRenderMode(usd_vk::RenderMode mode);
    void setDebugView(usd_vk::DebugView view);
    void setTonemapMode(usd_vk::TonemapMode mode);
    void setForceDisableRT(bool disable);
    void setExposure(float exposure);
    void setRequestedCameraIndex(int index);
    bool selectSceneCamera(int index);
    void resetCameraToSceneDefault();

    // Timing
    float getDeltaTime() const { return m_deltaTime; }
    float getElapsedTime() const { return m_elapsedTime; }

    /**
     * @brief Single coherent animation time in seconds derived from m_currentFrame.
     */
    double getCurrentTime() const;

    // Animation controls
    void setPlaybackSpeed(float speed);
    float getPlaybackSpeed() const { return m_playbackSpeed; }

    void setLoop(bool loop) { m_loop = loop; }
    bool isLoop() const { return m_loop; }

    void setPlaying(bool playing) { m_playing = playing; }
    bool isPlaying() const { return m_playing; }

    void togglePlayback();
    void seekFrame(float frame);
    void stepFrames(int delta);
    void previousFrame();
    void nextFrame();

    // UI helpers
    void openFileDialog();
    void setWireframeMode(bool enabled);

    // Input & window event handlers (called from GLFW callbacks)
    void handleFramebufferResize(uint32_t width, uint32_t height);
    void handleMouseButton(int button, int action, int mods);
    void handleMouseMotion(double xpos, double ypos);
    void handleMouseScroll(double yoffset);
    void clearMouseDragState();
    bool isMouseDragging() const { return m_mouseLeftPressed || m_mouseRightPressed; }

private:
    bool createWindow(const std::string& title, int width, int height, bool headless);
    void destroyWindow();
    void mainLoop();
    void handleInput();
    void setupUICallbacks();
    void refreshSceneUIState();

    static_assert(std::atomic<bool>::is_always_lock_free,
                  "std::atomic<bool> must be lock-free for async-signal-safe shutdown");
    static std::atomic<bool> s_globalShutdownRequested;

    std::unique_ptr<VulkanContext> m_context;
    std::unique_ptr<Renderer> m_renderer;
    std::unique_ptr<Scene> m_scene;
    std::unique_ptr<Camera> m_camera;

    // ImGui components
    std::unique_ptr<usd_vk::ImGuiContext> m_imguiContext;
    std::unique_ptr<usd_vk::ImGuiRenderer> m_imguiRenderer;
    std::unique_ptr<usd_vk::ImGuiUI> m_imguiUI;

    GLFWwindow* m_window = nullptr;
    bool m_glfwInitialized = false;
    bool m_headless = false;
    int m_windowWidth = 1280;
    int m_windowHeight = 720;

    std::atomic<bool> m_running{false};
    bool m_initialized = false;

    // Pending / active GI settings & camera selection
    usd_vk::LumenGISettings m_initialGISettings{};
    int m_requestedCameraIndex = 0;
    int m_activeCameraIndex = -1;

    // Output capture paths
    std::filesystem::path m_screenshotPath;
    std::filesystem::path m_exrOutputPath;

    // Timing & playback
    float m_deltaTime = 0.0f;
    float m_elapsedTime = 0.0f;
    float m_lastFrameTime = 0.0f;
    float m_playbackSpeed = 1.0f;
    double m_framesPerSecond = 24.0;

    bool m_playing = true;
    float m_currentFrame = 0.0f;
    float m_startFrame = 0.0f;
    float m_endFrame = 100.0f;
    bool m_loop = true;

    uint64_t m_maxFrames = 0;
    uint64_t m_renderedFrames = 0;

    // Mouse input state for orbit/pan controls
    bool m_mouseLeftPressed = false;
    bool m_mouseRightPressed = false;
    bool m_hasLastMousePos = false;
    double m_lastMouseX = 0.0;
    double m_lastMouseY = 0.0;
};

// Global application pointer (kept for backward compatibility; callbacks prefer glfwGetWindowUserPointer)
extern Application* g_application;
