#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace usd_vk {

enum class RenderMode : uint8_t {
    Solid = 0,
    Wireframe,
    OpenPBR,
    HybridGI,
};

enum class DebugView : uint8_t {
    Final = 0,
    Albedo,
    Normals,
    RoughnessMetallic,
    DirectLighting,
    IndirectGI,
};

/**
 * @brief Main UI for USD Vulkan Engine.
 *
 * Provides menu bar, USD/MaterialX file loader, playback controls,
 * rendering/GI debug controls, and viewport stats overlay.
 */
class ImGuiUI {
public:
    using LoadFileCallback = std::function<void(const std::string&)>;
    using ExitCallback = std::function<void()>;
    using PlayPauseCallback = std::function<void()>;
    using StepFrameCallback = std::function<void(int)>;
    using SeekFrameCallback = std::function<void(float)>;
    using PlaybackSpeedCallback = std::function<void(float)>;
    using LoopCallback = std::function<void(bool)>;
    using WireframeCallback = std::function<void(bool)>;
    using RenderModeCallback = std::function<void(RenderMode)>;
    using DebugViewCallback = std::function<void(DebugView)>;
    using ResetCameraCallback = std::function<void()>;

    ImGuiUI();
    ~ImGuiUI() = default;

    // Callbacks
    void setLoadFileCallback(LoadFileCallback cb) { m_loadFileCallback = std::move(cb); }
    void setExitCallback(ExitCallback cb) { m_exitCallback = std::move(cb); }
    void setPlayPauseCallback(PlayPauseCallback cb) { m_playPauseCallback = std::move(cb); }
    void setStepFrameCallback(StepFrameCallback cb) { m_stepFrameCallback = std::move(cb); }
    void setSeekFrameCallback(SeekFrameCallback cb) { m_seekFrameCallback = std::move(cb); }
    void setPlaybackSpeedCallback(PlaybackSpeedCallback cb) { m_playbackSpeedCallback = std::move(cb); }
    void setLoopCallback(LoopCallback cb) { m_loopCallback = std::move(cb); }
    void setWireframeCallback(WireframeCallback cb) { m_wireframeCallback = std::move(cb); }
    void setRenderModeCallback(RenderModeCallback cb) { m_renderModeCallback = std::move(cb); }
    void setDebugViewCallback(DebugViewCallback cb) { m_debugViewCallback = std::move(cb); }
    void setResetCameraCallback(ResetCameraCallback cb) { m_resetCameraCallback = std::move(cb); }

    // Rendering / GI state
    void setWireframeMode(bool wireframe);
    bool isWireframeMode() const { return m_wireframeMode; }

    void setRenderMode(RenderMode mode);
    RenderMode getRenderMode() const { return m_renderMode; }

    void setDebugView(DebugView view) { m_debugView = view; }
    DebugView getDebugView() const { return m_debugView; }

    void setRayTracingSupported(bool supported) { m_rayTracingSupported = supported; }
    bool isRayTracingSupported() const { return m_rayTracingSupported; }

    // Playback state
    void setPlaying(bool playing) { m_playing = playing; }
    bool isPlaying() const { return m_playing; }

    void setCurrentFrame(float frame) { m_currentFrame = frame; }
    float getCurrentFrame() const { return m_currentFrame; }

    void setPlaybackSpeed(float speed) { m_playbackSpeed = speed; }
    float getPlaybackSpeed() const { return m_playbackSpeed; }

    void setLoop(bool loop) { m_loop = loop; }
    bool isLoop() const { return m_loop; }

    void setFrameRange(float start, float end) {
        m_startFrame = start;
        m_endFrame = end;
    }

    // Current file
    void setCurrentFile(const std::string& file);
    const std::string& getCurrentFile() const { return m_currentFile; }

    /**
     * @brief Build all UI widgets for the current frame.
     * Call after ImGui::NewFrame() and before ImGui::Render().
     */
    void render();

    void renderMainMenuBar();
    void renderFileLoader();
    void renderPlaybackControls();
    void renderStats();

    void showFileLoader() { m_showFileLoader = true; }
    void showStats(bool show) { m_showStats = show; }

private:
    void copyPathToBuffer(const std::string& path);

    // Callbacks
    LoadFileCallback m_loadFileCallback;
    ExitCallback m_exitCallback;
    PlayPauseCallback m_playPauseCallback;
    StepFrameCallback m_stepFrameCallback;
    SeekFrameCallback m_seekFrameCallback;
    PlaybackSpeedCallback m_playbackSpeedCallback;
    LoopCallback m_loopCallback;
    WireframeCallback m_wireframeCallback;
    RenderModeCallback m_renderModeCallback;
    DebugViewCallback m_debugViewCallback;
    ResetCameraCallback m_resetCameraCallback;

    // Playback & display state
    bool m_playing = false;
    bool m_loop = true;
    float m_playbackSpeed = 1.0f;
    bool m_wireframeMode = false;
    RenderMode m_renderMode = RenderMode::Solid;
    DebugView m_debugView = DebugView::Final;
    bool m_rayTracingSupported = false;
    float m_currentFrame = 0.0f;
    float m_startFrame = 0.0f;
    float m_endFrame = 100.0f;
    std::string m_currentFile;
    std::vector<std::string> m_recentFiles;

    // Window visibility
    bool m_showFileLoader = false;
    bool m_showStats = true;

    // File path input buffer (always null-terminated)
    char m_filePathBuffer[512] = "";
};

} // namespace usd_vk
