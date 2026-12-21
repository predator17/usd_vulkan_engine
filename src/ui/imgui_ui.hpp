#pragma once

#include "render/gi/gi_types.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace usd_vk {

struct VariantSetUIInfo {
    std::string primPath;
    std::string variantSetName;
    std::vector<std::string> variants;
    std::string currentSelection;
};

/**
 * @brief Main UI for USD Vulkan Engine.
 *
 * Provides menu bar, USD/MaterialX file loader, playback controls,
 * Lumen GI / OpenPBR / Tonemapping controls, scene camera & USD variant selectors,
 * and viewport telemetry stats overlay.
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
    using TonemapModeCallback = std::function<void(TonemapMode)>;
    using GISettingsCallback = std::function<void(const LumenGISettings&)>;
    using CameraSelectCallback = std::function<void(int)>;
    using VariantSelectCallback = std::function<void(const std::string&, const std::string&, const std::string&)>;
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
    void setTonemapModeCallback(TonemapModeCallback cb) { m_tonemapModeCallback = std::move(cb); }
    void setGISettingsCallback(GISettingsCallback cb) { m_giSettingsCallback = std::move(cb); }
    void setCameraSelectCallback(CameraSelectCallback cb) { m_cameraSelectCallback = std::move(cb); }
    void setVariantSelectCallback(VariantSelectCallback cb) { m_variantSelectCallback = std::move(cb); }
    void setResetCameraCallback(ResetCameraCallback cb) { m_resetCameraCallback = std::move(cb); }

    // Rendering / GI state
    void setWireframeMode(bool wireframe);
    bool isWireframeMode() const { return m_wireframeMode; }

    void setRenderMode(RenderMode mode);
    RenderMode getRenderMode() const { return m_giSettings.renderMode; }

    void setDebugView(DebugView view) { m_giSettings.debugView = view; }
    DebugView getDebugView() const { return m_giSettings.debugView; }

    void setTonemapMode(TonemapMode mode) { m_giSettings.tonemapMode = mode; }
    TonemapMode getTonemapMode() const { return m_giSettings.tonemapMode; }

    void setGISettings(const LumenGISettings& settings);
    const LumenGISettings& getGISettings() const { return m_giSettings; }

    void setGIStats(const LumenGIStats& stats) { m_giStats = stats; }

    void setRayTracingSupported(bool supported) { m_rayTracingSupported = supported; }
    bool isRayTracingSupported() const { return m_rayTracingSupported; }

    // Scene cameras & USD variants
    void setSceneCameras(const std::vector<std::string>& cameraNames, int activeIndex);
    void setVariantSets(const std::vector<VariantSetUIInfo>& variantSets);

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
    void renderGIControls();
    void renderStats();

    void showFileLoader() { m_showFileLoader = true; }
    void showStats(bool show) { m_showStats = show; }
    void showGIControls(bool show) { m_showGIControls = show; }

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
    TonemapModeCallback m_tonemapModeCallback;
    GISettingsCallback m_giSettingsCallback;
    CameraSelectCallback m_cameraSelectCallback;
    VariantSelectCallback m_variantSelectCallback;
    ResetCameraCallback m_resetCameraCallback;

    // Playback & display state
    bool m_playing = false;
    bool m_loop = true;
    float m_playbackSpeed = 1.0f;
    bool m_wireframeMode = false;
    LumenGISettings m_giSettings{};
    LumenGIStats m_giStats{};
    RenderMode m_prevNonWireframeMode = RenderMode::LumenGI;
    bool m_rayTracingSupported = false;
    float m_currentFrame = 0.0f;
    float m_startFrame = 0.0f;
    float m_endFrame = 100.0f;
    std::string m_currentFile;
    std::vector<std::string> m_recentFiles;

    // Scene cameras & USD variant sets
    std::vector<std::string> m_cameraNames;
    int m_activeCameraIndex = -1;
    std::vector<VariantSetUIInfo> m_variantSets;

    // Window visibility
    bool m_showFileLoader = false;
    bool m_showStats = true;
    bool m_showGIControls = false;

    // File path input buffer (always null-terminated)
    char m_filePathBuffer[512] = "";
};

} // namespace usd_vk
