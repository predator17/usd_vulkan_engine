#pragma once

#include "core/bounds.hpp"
#include "render/gi/gi_types.hpp"
#include "render/gi/gpu_culling.hpp"
#include "render/gi/gpu_profiler.hpp"
#include "render/gi/temporal_upscaler.hpp"
#include "render/texture_manager.hpp"
#include "scene/scene.hpp"
#include "scene/selection.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace usd_vk {

struct VariantSetUIInfo {
    std::string primPath;
    std::string variantSetName;
    std::vector<std::string> variants;
    std::string currentSelection;
};

struct GpuTelemetryUIInfo {
    std::vector<GpuPassTiming> passTimings;
    double totalGpuMs = 0.0;
    bool profilerSupported = false;
    GpuCullStats cullStats{};
    TextureResidencyStats textureResidency{};
    bool dedicatedAsyncCompute = false;
    uint32_t recorderWorkerCount = 0u;
    uint32_t renderWidth = 0u;
    uint32_t renderHeight = 0u;
    uint32_t displayWidth = 0u;
    uint32_t displayHeight = 0u;
    uint32_t volumeCount = 0u;
    uint32_t shaderReloadCount = 0u;
    std::string shaderReloadStatus = "Idle";
};

struct MarqueeOverlayState {
    bool active = false;
    float x0 = 0.0f;
    float y0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;
    SelectionOp op = SelectionOp::Replace;
};

/**
 * @brief Main UI for USD Vulkan Engine.
 *
 * Provides menu bar, USD/MaterialX file loader, playback controls,
 * Scene Outliner / Hierarchy panel, Skeleton Joint Inspector panel,
 * GPU Timestamp Profiler & Telemetry overlay, and Lumen GI / Upscaling /
 * Wave 2 GPU feature & Shader Hot-Reload controls.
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
    using PrimVisibilityCallback = std::function<void(const std::string&, bool)>;
    using PrimSelectCallback = std::function<void(const std::string&)>;
    using SelectionSelectCallback = std::function<void(const SelectionItem&, SelectionOp)>;
    using ClearSelectionCallback = std::function<void()>;
    using FrameSelectionCallback = std::function<void()>;
    using UndoCallback = std::function<void()>;
    using RedoCallback = std::function<void()>;
    using SelectionOutlineCallback = std::function<void(bool)>;
    using FrameBoundsCallback = std::function<void(const Bounds&)>;
    using GpuSkinningCallback = std::function<void(bool)>;
    using GpuCullingCallback = std::function<void(bool)>;
    using MaterialXLiveShadersCallback = std::function<void(bool)>;
    using VolumetricsCallback = std::function<void(bool)>;
    using UpscalerConfigCallback = std::function<void(const UpscalerConfig&)>;
    using AsyncComputeCallback = std::function<void(bool)>;
    using MultithreadedRecordingCallback = std::function<void(bool)>;
    using ShaderHotReloadCallback = std::function<void(bool)>;
    using ManualShaderReloadCallback = std::function<void()>;
    using ResetAccumulationCallback = std::function<void()>;

    static constexpr float kCompactViewportWidth = 960.0f;
    static constexpr float kCompactViewportHeight = 540.0f;

    [[nodiscard]] static bool isCompactViewportSize(float width, float height, float dpiScale = 1.0f) noexcept {
        const float safeDpi = (dpiScale > 0.1f) ? dpiScale : 1.0f;
        return (width / safeDpi) < kCompactViewportWidth || (height / safeDpi) < kCompactViewportHeight;
    }

    ImGuiUI();
    ~ImGuiUI();

    // Non-copyable, non-movable (manages global ImGuiFileDialog singleton lifetime)
    ImGuiUI(const ImGuiUI&) = delete;
    ImGuiUI& operator=(const ImGuiUI&) = delete;
    ImGuiUI(ImGuiUI&&) = delete;
    ImGuiUI& operator=(ImGuiUI&&) = delete;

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
    void setPrimVisibilityCallback(PrimVisibilityCallback cb) { m_primVisibilityCallback = std::move(cb); }
    void setPrimSelectCallback(PrimSelectCallback cb) { m_primSelectCallback = std::move(cb); }
    void setSelectionSelectCallback(SelectionSelectCallback cb) { m_selectionSelectCallback = std::move(cb); }
    void setClearSelectionCallback(ClearSelectionCallback cb) { m_clearSelectionCallback = std::move(cb); }
    void setFrameSelectionCallback(FrameSelectionCallback cb) { m_frameSelectionCallback = std::move(cb); }
    void setUndoCallback(UndoCallback cb) { m_undoCallback = std::move(cb); }
    void setRedoCallback(RedoCallback cb) { m_redoCallback = std::move(cb); }
    void setSelectionOutlineCallback(SelectionOutlineCallback cb) { m_selectionOutlineCallback = std::move(cb); }
    void setFrameBoundsCallback(FrameBoundsCallback cb) { m_frameBoundsCallback = std::move(cb); }
    void setGpuSkinningCallback(GpuSkinningCallback cb) { m_gpuSkinningCallback = std::move(cb); }
    void setGpuCullingCallback(GpuCullingCallback cb) { m_gpuCullingCallback = std::move(cb); }
    void setMaterialXLiveShadersCallback(MaterialXLiveShadersCallback cb) { m_mtlxLiveShadersCallback = std::move(cb); }
    void setVolumetricsCallback(VolumetricsCallback cb) { m_volumetricsCallback = std::move(cb); }
    void setUpscalerConfigCallback(UpscalerConfigCallback cb) { m_upscalerConfigCallback = std::move(cb); }
    void setAsyncComputeCallback(AsyncComputeCallback cb) { m_asyncComputeCallback = std::move(cb); }
    void setMultithreadedRecordingCallback(MultithreadedRecordingCallback cb) { m_mtRecordingCallback = std::move(cb); }
    void setShaderHotReloadCallback(ShaderHotReloadCallback cb) { m_shaderHotReloadCallback = std::move(cb); }
    void setManualShaderReloadCallback(ManualShaderReloadCallback cb) { m_manualShaderReloadCallback = std::move(cb); }
    void setResetAccumulationCallback(ResetAccumulationCallback cb) { m_resetAccumulationCallback = std::move(cb); }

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
    void setGpuTelemetry(const GpuTelemetryUIInfo& telemetry);
    [[nodiscard]] GpuTelemetryUIInfo& mutableGpuTelemetry() noexcept { return m_telemetry; }

    void setRayTracingSupported(bool supported) { m_rayTracingSupported = supported; }
    bool isRayTracingSupported() const { return m_rayTracingSupported; }

    void setGpuDeviceName(std::string name) { m_gpuDeviceName = std::move(name); }
    [[nodiscard]] const std::string& getGpuDeviceName() const noexcept { return m_gpuDeviceName; }

    // Wave 2 GPU feature toggles synced from Renderer/Application
    void setGpuSkinningEnabled(bool enabled) { m_gpuSkinningEnabled = enabled; }
    bool isGpuSkinningEnabled() const { return m_gpuSkinningEnabled; }

    void setGpuCullingEnabled(bool enabled) { m_gpuCullingEnabled = enabled; }
    bool isGpuCullingEnabled() const { return m_gpuCullingEnabled; }

    void setMaterialXLiveShadersEnabled(bool enabled) { m_mtlxLiveShadersEnabled = enabled; }
    bool isMaterialXLiveShadersEnabled() const { return m_mtlxLiveShadersEnabled; }

    void setVolumetricsEnabled(bool enabled) { m_volumetricsEnabled = enabled; }
    bool isVolumetricsEnabled() const { return m_volumetricsEnabled; }

    void setUpscalerConfig(const UpscalerConfig& config) { m_upscalerConfig = config; }
    const UpscalerConfig& getUpscalerConfig() const { return m_upscalerConfig; }

    void setAsyncComputeEnabled(bool enabled) { m_asyncComputeEnabled = enabled; }
    bool isAsyncComputeEnabled() const { return m_asyncComputeEnabled; }

    void setMultithreadedRecording(bool enabled) { m_mtRecordingEnabled = enabled; }
    bool isMultithreadedRecording() const { return m_mtRecordingEnabled; }

    void setShaderHotReloadEnabled(bool enabled) { m_shaderHotReloadEnabled = enabled; }
    bool isShaderHotReloadEnabled() const { return m_shaderHotReloadEnabled; }

    void setLinearizeColorsForSrgb(bool enabled) noexcept { m_linearizeColors = enabled; }
    [[nodiscard]] bool isLinearizeColorsForSrgb() const noexcept { return m_linearizeColors; }

    void setSelectionOutlineEnabled(bool enabled) noexcept { m_selectionOutlineEnabled = enabled; }
    [[nodiscard]] bool isSelectionOutlineEnabled() const noexcept { return m_selectionOutlineEnabled; }

    void setUndoRedoState(bool canUndo, std::string undoLabel, bool canRedo, std::string redoLabel);

    void setMarqueeOverlay(const MarqueeOverlayState& state) noexcept { m_marquee = state; }
    [[nodiscard]] const MarqueeOverlayState& getMarqueeOverlay() const noexcept { return m_marquee; }

    // Scene cameras, USD variants, Hierarchy Outliner & Skeleton Inspector
    void setSceneCameras(const std::vector<std::string>& cameraNames, int activeIndex);
    void setVariantSets(const std::vector<VariantSetUIInfo>& variantSets);
    void setHierarchy(const std::vector<SceneHierarchyNode>& hierarchy);
    void setSkeletonInspectors(const std::vector<SkeletonInspectorData>& skeletons);
    void setSelection(const SelectionSet& selection, bool revealInOutliner = false);
    [[nodiscard]] const SelectionSet& getSelection() const noexcept { return m_selection; }
    void setSelectedPrimPath(const std::string& primPath);
    [[nodiscard]] const std::string& getSelectedPrimPath() const noexcept { return m_selection.primaryPrimPath(); }
    [[nodiscard]] static std::string formatPrimBadge(const PrimSelectionSummary& summary);
    [[nodiscard]] std::string formatSelectionSummary() const;
    void setOutlinerAutoExpandDepth(int depth) noexcept { m_outlinerDefaultExpandDepth = depth > 1 ? depth : 1; }
    [[nodiscard]] int getOutlinerAutoExpandDepth() const noexcept { return m_outlinerDefaultExpandDepth; }

    // Playback state
    void setPlaying(bool playing) { m_playing = playing; }
    bool isPlaying() const { return m_playing; }

    void setCurrentFrame(float frame) { m_currentFrame = frame; }
    float getCurrentFrame() const { return m_currentFrame; }

    void setPlaybackSpeed(float speed) { m_playbackSpeed = speed; }
    float getPlaybackSpeed() const { return m_playbackSpeed; }

    void setLoop(bool loop) { m_loop = loop; }
    bool isLoop() const { return m_loop; }

    void setFrameRange(float start, float end);

    // Current file
    void setCurrentFile(const std::string& file);
    const std::string& getCurrentFile() const { return m_currentFile; }

    /**
     * @brief Build all UI widgets for the current frame.
     * Call after ImGui::NewFrame() and before ImGui::Render().
     */
    void render();

    void renderMainMenuBar();
    void renderMarqueeOverlay();
    void renderFileLoader();
    void renderPlaybackControls();
    void renderGIControls();
    void renderStats();
    void renderSceneOutliner();
    void renderSkeletonInspector();
    void renderGpuProfiler();

    void showFileLoader() { m_showFileLoader = true; }
    void showStats(bool show) { m_showStats = show; }
    void showGIControls(bool show) { m_showGIControls = show; }
    void showSceneOutliner(bool show) { m_showOutliner = show; }
    void showSkeletonInspector(bool show) { m_showSkeletonInspector = show; }
    void showGpuProfiler(bool show) { m_showGpuProfiler = show; }

    /**
     * @brief Dismiss the topmost open file dialog (ImGuiFileDialog or Open File window).
     * @return true if a dialog was open and dismissed; false otherwise.
     */
    bool dismissActiveDialog();

    [[nodiscard]] bool isStatsVisible() const noexcept { return m_showStats; }
    [[nodiscard]] bool isStatsCompact() const noexcept { return m_statsRenderedCompact; }
    void setStatsExpandedInCompact(bool expanded) noexcept { m_statsExpandedInCompact = expanded; }
    [[nodiscard]] bool isStatsExpandedInCompact() const noexcept { return m_statsExpandedInCompact; }
    [[nodiscard]] bool isFileLoaderVisible() const noexcept { return m_showFileLoader; }
    [[nodiscard]] bool isSceneOutlinerVisible() const noexcept { return m_showOutliner; }
    [[nodiscard]] bool isSkeletonInspectorVisible() const noexcept { return m_showSkeletonInspector; }
    [[nodiscard]] bool isGpuProfilerVisible() const noexcept { return m_showGpuProfiler; }
    [[nodiscard]] bool isGIControlsVisible() const noexcept { return m_showGIControls; }

private:
    struct CachedSkeletonTree {
        std::string skeletonPath;
        std::string headerLabel;
        uint32_t jointCount = 0u;
        std::vector<int32_t> jointParents;
        std::vector<std::vector<uint32_t>> children;
        std::vector<uint32_t> roots;
    };

    struct PendingOutlinerActions {
        bool hasVisibilityToggle = false;
        std::string visibilityPrimPath;
        bool visibilityValue = true;

        bool hasSelect = false;
        SelectionItem selectItem{};
        SelectionOp selectOp = SelectionOp::Replace;

        bool hasClearSelection = false;
        bool hasFrameSelection = false;

        bool hasFrameBounds = false;
        Bounds frameBounds{};

        bool hasResetCamera = false;
    };

    void copyPathToBuffer(const std::string& path);
    void closeFileDialogIfOpen();
    void renderHierarchyNodeRecursive(int32_t nodeIdx, int depth, PendingOutlinerActions& pending);
    void renderJointNodeRecursive(const SkeletonInspectorData& skel, const std::vector<std::vector<uint32_t>>& children,
                                  uint32_t jointIdx);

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
    PrimVisibilityCallback m_primVisibilityCallback;
    PrimSelectCallback m_primSelectCallback;
    SelectionSelectCallback m_selectionSelectCallback;
    ClearSelectionCallback m_clearSelectionCallback;
    FrameSelectionCallback m_frameSelectionCallback;
    UndoCallback m_undoCallback;
    RedoCallback m_redoCallback;
    SelectionOutlineCallback m_selectionOutlineCallback;
    FrameBoundsCallback m_frameBoundsCallback;
    GpuSkinningCallback m_gpuSkinningCallback;
    GpuCullingCallback m_gpuCullingCallback;
    MaterialXLiveShadersCallback m_mtlxLiveShadersCallback;
    VolumetricsCallback m_volumetricsCallback;
    UpscalerConfigCallback m_upscalerConfigCallback;
    AsyncComputeCallback m_asyncComputeCallback;
    MultithreadedRecordingCallback m_mtRecordingCallback;
    ShaderHotReloadCallback m_shaderHotReloadCallback;
    ManualShaderReloadCallback m_manualShaderReloadCallback;
    ResetAccumulationCallback m_resetAccumulationCallback;

    // Playback & display state
    bool m_playing = false;
    bool m_loop = true;
    float m_playbackSpeed = 1.0f;
    bool m_wireframeMode = false;
    LumenGISettings m_giSettings{};
    LumenGIStats m_giStats{};
    GpuTelemetryUIInfo m_telemetry{};
    RenderMode m_prevNonWireframeMode = RenderMode::LumenGI;
    bool m_rayTracingSupported = false;
    std::string m_gpuDeviceName;
    float m_currentFrame = 0.0f;
    float m_startFrame = 0.0f;
    float m_endFrame = 100.0f;
    std::string m_currentFile;
    std::string m_shortCurrentFile;
    std::vector<std::string> m_recentFiles;

    // Wave 2 GPU controls state
    UpscalerConfig m_upscalerConfig{UpscalerBackend::None, 1.0f, 0.25f, true};
    bool m_gpuSkinningEnabled = false;
    bool m_gpuCullingEnabled = true;
    bool m_mtlxLiveShadersEnabled = false;
    bool m_volumetricsEnabled = true;
    bool m_asyncComputeEnabled = false;
    bool m_mtRecordingEnabled = false;
    bool m_shaderHotReloadEnabled = false;

    // Scene cameras, USD variant sets, hierarchy & skeletons
    std::vector<std::string> m_cameraNames;
    int m_activeCameraIndex = -1;
    std::vector<VariantSetUIInfo> m_variantSets;
    std::vector<SceneHierarchyNode> m_hierarchy;
    std::vector<SkeletonInspectorData> m_skeletons;
    std::vector<CachedSkeletonTree> m_cachedSkeletonTrees;
    SelectionSet m_selection;
    bool m_pendingOutlinerReveal = false;
    bool m_selectionOutlineEnabled = true;
    bool m_linearizeColors = false;
    bool m_canUndo = false;
    bool m_canRedo = false;
    std::string m_undoLabel;
    std::string m_redoLabel;
    MarqueeOverlayState m_marquee{};
    int m_outlinerDefaultExpandDepth = 1;

    // Window visibility & responsive HUD state
    bool m_showFileLoader = false;
    bool m_showStats = true;
    bool m_statsRenderedCompact = false;
    bool m_statsLayoutInitialized = false;
    bool m_statsLastLayoutCompact = false;
    bool m_statsLastViewportCompact = false;
    bool m_statsExpandedInCompact = false;
    bool m_statsHasLastWindowRect = false;
    float m_statsLastPosX = 0.0f;
    float m_statsLastPosY = 0.0f;
    float m_statsLastSizeX = 0.0f;
    float m_statsLastSizeY = 0.0f;
    bool m_showGIControls = false;
    bool m_showOutliner = false;
    bool m_showSkeletonInspector = false;
    bool m_showGpuProfiler = false;

    // File path input buffer (always null-terminated)
    char m_filePathBuffer[4096] = "";
};

} // namespace usd_vk
