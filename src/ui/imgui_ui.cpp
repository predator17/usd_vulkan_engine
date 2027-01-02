#include "imgui_ui.hpp"

#include "ImGuiFileDialog.h"
#include "imgui.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <optional>
#include <ranges>
#include <utility>

namespace usd_vk {

namespace {

const char* renderModeName(RenderMode mode) {
    switch (mode) {
    case RenderMode::Solid: return "Solid";
    case RenderMode::Wireframe: return "Wireframe";
    case RenderMode::OpenPBR: return "OpenPBR (Direct + Env)";
    case RenderMode::LumenGI: return "Lumen GI (Hybrid RT)";
    case RenderMode::RayTracer: return "Ray Tracer (HW RT)";
    case RenderMode::PathTracer: return "Path Tracer (Unbiased PT)";
    }
    return "Lumen GI (Hybrid RT)";
}

const char* debugViewName(DebugView view) {
    switch (view) {
    case DebugView::Final: return "Final";
    case DebugView::Albedo: return "Albedo";
    case DebugView::Normals: return "Normals";
    case DebugView::RoughnessMetallic: return "Roughness / Metallic";
    case DebugView::DirectLighting: return "Direct Lighting";
    case DebugView::IndirectGI: return "Indirect GI";
    case DebugView::Reflections: return "Reflections";
    case DebugView::SurfaceCache: return "Surface Cache";
    case DebugView::MotionVectors: return "Motion Vectors";
    }
    return "Final";
}

const char* tonemapModeName(TonemapMode mode) {
    switch (mode) {
    case TonemapMode::ACES: return "ACES Filmic";
    case TonemapMode::AgX: return "AgX";
    case TonemapMode::None: return "None (Linear)";
    }
    return "ACES Filmic";
}

constexpr const char* kUsdFileDialogKey = "ChooseUSDFile";
constexpr const char* kUsdFileFilter = "USD & MaterialX{.usda,.usdc,.usd,.usdz,.mtlx},.usda,.usdc,.usd,.usdz,.mtlx";

float srgbToLinearChannel(float c) {
    c = std::clamp(c, 0.0f, 1.0f);
    if (c <= 0.04045f) {
        return c / 12.92f;
    }
    return std::pow((c + 0.055f) / 1.055f, 2.4f);
}

ImVec4 makeUiColorVec4(float r, float g, float b, float a, bool linearize) {
    if (linearize) {
        return ImVec4(srgbToLinearChannel(r), srgbToLinearChannel(g), srgbToLinearChannel(b), a);
    }
    return ImVec4(r, g, b, a);
}

ImU32 makeUiColorU32(float r, float g, float b, float a, bool linearize) {
    return ImGui::ColorConvertFloat4ToU32(makeUiColorVec4(r, g, b, a, linearize));
}

std::string truncateLeftPath(const std::string& path, size_t maxLen) {
    if (path.size() <= maxLen || maxLen < 4u) {
        return path;
    }
    return "..." + path.substr(path.size() - (maxLen - 3u));
}

} // namespace

ImGuiUI::ImGuiUI() {
    m_filePathBuffer[0] = '\0';
}

ImGuiUI::~ImGuiUI() {
    closeFileDialogIfOpen();
}

void ImGuiUI::setFrameRange(float start, float end) {
    if (!std::isfinite(start)) {
        start = 0.0f;
    }
    if (!std::isfinite(end)) {
        end = start;
    }
    if (start > end) {
        std::swap(start, end);
    }
    m_startFrame = start;
    m_endFrame = end;
}

void ImGuiUI::closeFileDialogIfOpen() {
    if (IGFD::FileDialog::Instance()->IsOpened(kUsdFileDialogKey)) {
        IGFD::FileDialog::Instance()->Close();
    }
}

bool ImGuiUI::dismissActiveDialog() {
    if (IGFD::FileDialog::Instance()->IsOpened(kUsdFileDialogKey)) {
        IGFD::FileDialog::Instance()->Close();
        return true;
    }
    if (m_showFileLoader) {
        m_showFileLoader = false;
        closeFileDialogIfOpen();
        return true;
    }
    return false;
}

void ImGuiUI::setGpuTelemetry(const GpuTelemetryUIInfo& telemetry) {
    m_telemetry.passTimings.assign(telemetry.passTimings.begin(), telemetry.passTimings.end());
    m_telemetry.totalGpuMs = telemetry.totalGpuMs;
    m_telemetry.profilerSupported = telemetry.profilerSupported;
    m_telemetry.cullStats = telemetry.cullStats;
    m_telemetry.textureResidency = telemetry.textureResidency;
    m_telemetry.dedicatedAsyncCompute = telemetry.dedicatedAsyncCompute;
    m_telemetry.recorderWorkerCount = telemetry.recorderWorkerCount;
    m_telemetry.renderWidth = telemetry.renderWidth;
    m_telemetry.renderHeight = telemetry.renderHeight;
    m_telemetry.displayWidth = telemetry.displayWidth;
    m_telemetry.displayHeight = telemetry.displayHeight;
    m_telemetry.volumeCount = telemetry.volumeCount;
    m_telemetry.shaderReloadCount = telemetry.shaderReloadCount;
    m_telemetry.shaderReloadStatus.assign(telemetry.shaderReloadStatus);
}

void ImGuiUI::setWireframeMode(bool wireframe) {
    m_wireframeMode = wireframe;
    if (wireframe) {
        if (m_giSettings.renderMode != RenderMode::Wireframe) {
            m_prevNonWireframeMode = m_giSettings.renderMode;
        }
        m_giSettings.renderMode = RenderMode::Wireframe;
    } else if (m_giSettings.renderMode == RenderMode::Wireframe) {
        m_giSettings.renderMode = m_prevNonWireframeMode;
    }
}

void ImGuiUI::setRenderMode(RenderMode mode) {
    m_giSettings.renderMode = mode;
    if (mode != RenderMode::Wireframe) {
        m_prevNonWireframeMode = mode;
    }
    m_wireframeMode = (mode == RenderMode::Wireframe);
}

void ImGuiUI::setGISettings(const LumenGISettings& settings) {
    m_giSettings = settings;
    if (settings.renderMode != RenderMode::Wireframe) {
        m_prevNonWireframeMode = settings.renderMode;
    }
    m_wireframeMode = (settings.renderMode == RenderMode::Wireframe);
}

void ImGuiUI::setSceneCameras(const std::vector<std::string>& cameraNames, int activeIndex) {
    m_cameraNames = cameraNames;
    m_activeCameraIndex = activeIndex;
}

void ImGuiUI::setVariantSets(const std::vector<VariantSetUIInfo>& variantSets) {
    m_variantSets = variantSets;
}

void ImGuiUI::setHierarchy(const std::vector<SceneHierarchyNode>& hierarchy) {
    m_hierarchy = hierarchy;
}

void ImGuiUI::setUndoRedoState(bool canUndo, std::string undoLabel, bool canRedo, std::string redoLabel) {
    m_canUndo = canUndo;
    m_undoLabel = std::move(undoLabel);
    m_canRedo = canRedo;
    m_redoLabel = std::move(redoLabel);
}

void ImGuiUI::setSelection(const SelectionSet& selection, bool revealInOutliner) {
    m_selection = selection;
    if (revealInOutliner && !m_selection.empty()) {
        m_pendingOutlinerReveal = true;
    } else if (m_selection.empty()) {
        m_pendingOutlinerReveal = false;
    }
}

void ImGuiUI::setSelectedPrimPath(const std::string& primPath) {
    if (primPath.empty()) {
        m_selection.clear();
        m_pendingOutlinerReveal = false;
    } else {
        m_selection.setSingle(primPath);
        m_pendingOutlinerReveal = true;
    }
}

std::string ImGuiUI::formatPrimBadge(const PrimSelectionSummary& summary) {
    if (summary.pointInstanceCount == 0u) {
        return {};
    }
    const int32_t displayIdx =
        (summary.primaryPointInstanceIndex >= 0) ? summary.primaryPointInstanceIndex : summary.firstPointInstanceIndex;
    if (summary.pointInstanceCount == 1u) {
        return "[#" + std::to_string(displayIdx) + "]";
    }
    return "[#" + std::to_string(displayIdx) + " +" + std::to_string(summary.pointInstanceCount - 1u) + "]";
}

std::string ImGuiUI::formatSelectionSummary() const {
    if (m_selection.empty()) {
        return "Selected: None";
    }
    const SelectionItem* primary = m_selection.primary();
    std::string out =
        "Selected: " + std::to_string(m_selection.size()) + (m_selection.size() == 1u ? " item" : " items");
    if (primary && primary->isValid()) {
        out += " | Active: " + primary->primPath;
        if (primary->isPointInstance()) {
            out += " [#" + std::to_string(primary->pointInstanceIndex) + "]";
        }
    }
    return out;
}

void ImGuiUI::setSkeletonInspectors(const std::vector<SkeletonInspectorData>& skeletons) {
    m_skeletons = skeletons;

    if (m_cachedSkeletonTrees.size() != m_skeletons.size()) {
        m_cachedSkeletonTrees.resize(m_skeletons.size());
    }

    for (size_t s = 0; s < m_skeletons.size(); ++s) {
        const auto& skel = m_skeletons[s];
        auto& cache = m_cachedSkeletonTrees[s];
        const bool topologyChanged = cache.skeletonPath != skel.skeletonPath || cache.jointCount != skel.jointCount ||
                                     cache.jointParents != skel.jointParents ||
                                     cache.children.size() != skel.jointNames.size();
        if (!topologyChanged) {
            continue;
        }

        cache.skeletonPath = skel.skeletonPath;
        cache.jointCount = skel.jointCount;
        cache.jointParents = skel.jointParents;
        cache.headerLabel =
            (skel.name.empty() ? skel.skeletonPath : skel.name) + " (" + std::to_string(skel.jointCount) + " joints)";

        const size_t n = skel.jointNames.size();
        cache.children.assign(n, {});
        cache.roots.clear();
        for (size_t j = 0; j < n; ++j) {
            const int32_t parent = (j < skel.jointParents.size()) ? skel.jointParents[j] : -1;
            if (parent >= 0 && std::cmp_less(parent, n) && std::cmp_not_equal(parent, j)) {
                cache.children[static_cast<size_t>(parent)].push_back(static_cast<uint32_t>(j));
            } else {
                cache.roots.push_back(static_cast<uint32_t>(j));
            }
        }
    }
}

void ImGuiUI::setCurrentFile(const std::string& file) {
    m_currentFile = file;
    if (m_currentFile.length() > 36) {
        m_shortCurrentFile = "..." + m_currentFile.substr(m_currentFile.length() - 33);
    } else {
        m_shortCurrentFile = m_currentFile;
    }
    copyPathToBuffer(file);

    if (!file.empty()) {
        auto it = std::ranges::find(m_recentFiles, file);
        if (it != m_recentFiles.end()) {
            m_recentFiles.erase(it);
        }
        m_recentFiles.insert(m_recentFiles.begin(), file);
        if (m_recentFiles.size() > 10) {
            m_recentFiles.resize(10);
        }
    }
}

void ImGuiUI::copyPathToBuffer(const std::string& path) {
    std::snprintf(m_filePathBuffer, sizeof(m_filePathBuffer), "%s", path.c_str());
}

void ImGuiUI::render() {
    renderMarqueeOverlay();
    renderMainMenuBar();
    renderPlaybackControls();
    if (m_showGIControls) {
        renderGIControls();
    }
    if (m_showOutliner) {
        renderSceneOutliner();
    }
    if (m_showSkeletonInspector) {
        renderSkeletonInspector();
    }
    if (m_showGpuProfiler) {
        renderGpuProfiler();
    }
    if (const ImGuiViewport* vp = ImGui::GetMainViewport(); vp != nullptr) {
        const float dpiScale = (ImGui::GetStyle().FontScaleDpi > 0.1f) ? ImGui::GetStyle().FontScaleDpi : 1.0f;
        if (!isCompactViewportSize(vp->Size.x, vp->Size.y, dpiScale)) {
            m_statsExpandedInCompact = false;
        }
    }
    if (m_showStats) {
        renderStats();
    } else {
        m_statsRenderedCompact = false;
    }
    if (m_showFileLoader) {
        renderFileLoader();
    } else {
        closeFileDialogIfOpen();
    }
}

void ImGuiUI::renderMarqueeOverlay() {
    if (!m_marquee.active) {
        return;
    }
    ImDrawList* drawList = ImGui::GetBackgroundDrawList();
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    if (!drawList || !viewport) {
        return;
    }

    const float minX = viewport->Pos.x + std::min(m_marquee.x0, m_marquee.x1);
    const float minY = viewport->Pos.y + std::min(m_marquee.y0, m_marquee.y1);
    const float maxX = viewport->Pos.x + std::max(m_marquee.x0, m_marquee.x1);
    const float maxY = viewport->Pos.y + std::max(m_marquee.y0, m_marquee.y1);
    if (maxX - minX < 1.0f && maxY - minY < 1.0f) {
        return;
    }

    // Color-code marquee box by selection set operation (orange Replace, cyan Add, violet Toggle).
    float r = 1.0f, g = 0.478f, b = 0.102f; // #FF7A1A
    if (m_marquee.op == SelectionOp::Add) {
        r = 0.220f;
        g = 0.741f;
        b = 0.973f; // #38BDF8
    } else if (m_marquee.op == SelectionOp::Toggle) {
        r = 0.753f;
        g = 0.518f;
        b = 0.988f; // #C084FC
    }

    const ImU32 fillCol = makeUiColorU32(r, g, b, 0.14f, m_linearizeColors);
    const ImU32 borderCol = makeUiColorU32(r, g, b, 0.92f, m_linearizeColors);
    drawList->AddRectFilled(ImVec2(minX, minY), ImVec2(maxX, maxY), fillCol, 1.0f);
    drawList->AddRect(ImVec2(minX, minY), ImVec2(maxX, maxY), borderCol, 1.0f, 0, 1.5f);
}

void ImGuiUI::renderMainMenuBar() {
    if (!ImGui::BeginMainMenuBar()) {
        return;
    }

    struct PendingVariantSelection {
        size_t index = 0;
        std::string primPath;
        std::string variantSetName;
        std::string variant;
    };

    bool pendingExit = false;
    bool pendingUndo = false;
    bool pendingRedo = false;
    bool pendingClearSelection = false;
    bool pendingFrameSelection = false;
    bool pendingResetCamera = false;
    std::optional<int> pendingCameraSelect;
    std::optional<PendingVariantSelection> pendingVariant;

    if (ImGui::BeginMenu("File")) {
        if (ImGui::MenuItem("Open USD / MaterialX...", "Ctrl+O")) {
            m_showFileLoader = true;
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Exit", "Ctrl+Q")) {
            pendingExit = true;
        }
        ImGui::EndMenu();
    }

    if (ImGui::BeginMenu("Edit")) {
        if (ImGui::MenuItem("Undo", "Ctrl+Z", false, m_canUndo)) {
            pendingUndo = true;
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && m_canUndo && !m_undoLabel.empty()) {
            ImGui::SetTooltip("Undo: %s", m_undoLabel.c_str());
        }

        if (ImGui::MenuItem("Redo", "Ctrl+Shift+Z", false, m_canRedo)) {
            pendingRedo = true;
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && m_canRedo && !m_redoLabel.empty()) {
            ImGui::SetTooltip("Redo: %s", m_redoLabel.c_str());
        }

        ImGui::Separator();

        if (ImGui::MenuItem("Clear Selection", "Esc", false, !m_selection.empty())) {
            pendingClearSelection = true;
        }
        if (ImGui::MenuItem("Frame Selected", "F")) {
            pendingFrameSelection = true;
        }
        ImGui::EndMenu();
    }

    if (ImGui::BeginMenu("View")) {
        ImGui::Checkbox("Show Stats", &m_showStats);
        ImGui::Checkbox("Lumen GI & Render Controls", &m_showGIControls);
        ImGui::Checkbox("Scene Outliner", &m_showOutliner);
        ImGui::Checkbox("Skeleton Inspector", &m_showSkeletonInspector);
        ImGui::Checkbox("GPU Profiler & Telemetry", &m_showGpuProfiler);
        ImGui::Separator();
        if (ImGui::MenuItem("Reset / Frame Camera", "Home")) {
            pendingResetCamera = true;
        }
        ImGui::Separator();

        bool selectionOutline = m_selectionOutlineEnabled;
        if (ImGui::Checkbox("Selection Outline", &selectionOutline)) {
            m_selectionOutlineEnabled = selectionOutline;
            if (m_selectionOutlineCallback) {
                m_selectionOutlineCallback(m_selectionOutlineEnabled);
            }
        }

        bool wireframe = m_wireframeMode;
        if (ImGui::Checkbox("Wireframe Mode", &wireframe)) {
            setWireframeMode(wireframe);
            if (m_wireframeCallback) {
                m_wireframeCallback(m_wireframeMode);
            }
            if (m_renderModeCallback) {
                m_renderModeCallback(m_giSettings.renderMode);
            }
        }

        if (ImGui::BeginMenu("Render Mode")) {
            const RenderMode modes[] = {
                RenderMode::LumenGI, RenderMode::RayTracer, RenderMode::PathTracer,
                RenderMode::OpenPBR, RenderMode::Solid,     RenderMode::Wireframe,
            };
            for (RenderMode mode : modes) {
                const bool selected = (m_giSettings.renderMode == mode);
                if (ImGui::MenuItem(renderModeName(mode), nullptr, selected)) {
                    const bool prevWireframe = m_wireframeMode;
                    setRenderMode(mode);
                    if (m_wireframeCallback && prevWireframe != m_wireframeMode) {
                        m_wireframeCallback(m_wireframeMode);
                    }
                    if (m_renderModeCallback) {
                        m_renderModeCallback(m_giSettings.renderMode);
                    }
                }
            }
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("GI / Material Debug")) {
            const DebugView views[] = {
                DebugView::Final,          DebugView::Albedo,     DebugView::Normals,     DebugView::RoughnessMetallic,
                DebugView::DirectLighting, DebugView::IndirectGI, DebugView::Reflections, DebugView::SurfaceCache,
                DebugView::MotionVectors,
            };
            for (DebugView view : views) {
                const bool selected = (m_giSettings.debugView == view);
                if (ImGui::MenuItem(debugViewName(view), nullptr, selected)) {
                    m_giSettings.debugView = view;
                    if (m_debugViewCallback) {
                        m_debugViewCallback(m_giSettings.debugView);
                    }
                }
            }
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Tonemapper")) {
            const TonemapMode modes[] = {
                TonemapMode::ACES,
                TonemapMode::AgX,
                TonemapMode::None,
            };
            for (TonemapMode mode : modes) {
                const bool selected = (m_giSettings.tonemapMode == mode);
                if (ImGui::MenuItem(tonemapModeName(mode), nullptr, selected)) {
                    m_giSettings.tonemapMode = mode;
                    if (m_tonemapModeCallback) {
                        m_tonemapModeCallback(m_giSettings.tonemapMode);
                    }
                }
            }
            ImGui::EndMenu();
        }

        if (!m_cameraNames.empty() && ImGui::BeginMenu("Scene Cameras")) {
            for (int i = 0; std::cmp_less(i, m_cameraNames.size()); ++i) {
                const bool selected = (m_activeCameraIndex == i);
                if (ImGui::MenuItem(m_cameraNames[static_cast<size_t>(i)].c_str(), nullptr, selected)) {
                    pendingCameraSelect = i;
                }
            }
            ImGui::EndMenu();
        }

        if (!m_variantSets.empty() && ImGui::BeginMenu("USD Variants")) {
            std::array<char, 512> labelBuf{};
            for (size_t vsIdx = 0; vsIdx < m_variantSets.size(); ++vsIdx) {
                const auto& vs = m_variantSets[vsIdx];
                ImGui::PushID(static_cast<int>(vsIdx));
                std::snprintf(labelBuf.data(), labelBuf.size(), "%s : %s", vs.primPath.c_str(),
                              vs.variantSetName.c_str());
                if (ImGui::BeginMenu(labelBuf.data())) {
                    for (const auto& variant : vs.variants) {
                        const bool selected = (vs.currentSelection == variant);
                        if (ImGui::MenuItem(variant.c_str(), nullptr, selected)) {
                            pendingVariant = PendingVariantSelection{.index = vsIdx,
                                                                     .primPath = vs.primPath,
                                                                     .variantSetName = vs.variantSetName,
                                                                     .variant = variant};
                        }
                    }
                    ImGui::EndMenu();
                }
                ImGui::PopID();
            }
            ImGui::EndMenu();
        }

        ImGui::EndMenu();
    }

    if (ImGui::BeginMenu("Help")) {
        if (ImGui::MenuItem("About")) {
            m_showStats = true;
        }
        ImGui::EndMenu();
    }

    ImGui::EndMainMenuBar();

    // Dispatch re-entrant callbacks strictly AFTER menu loops finish so container
    // updates (setVariantSets / setSceneCameras / setHierarchy) never invalidate iterators.
    if (pendingExit && m_exitCallback) {
        m_exitCallback();
    }
    if (pendingUndo && m_undoCallback) {
        m_undoCallback();
    }
    if (pendingRedo && m_redoCallback) {
        m_redoCallback();
    }
    if (pendingClearSelection && m_clearSelectionCallback) {
        m_clearSelectionCallback();
    }
    if (pendingFrameSelection) {
        if (m_frameSelectionCallback) {
            m_frameSelectionCallback();
        } else if (m_resetCameraCallback) {
            m_resetCameraCallback();
        }
    }
    if (pendingResetCamera && m_resetCameraCallback) {
        m_resetCameraCallback();
    }
    if (pendingCameraSelect.has_value()) {
        if (m_cameraSelectCallback) {
            m_cameraSelectCallback(*pendingCameraSelect);
        } else {
            m_activeCameraIndex = *pendingCameraSelect;
        }
    }
    if (pendingVariant.has_value()) {
        if (m_variantSelectCallback) {
            m_variantSelectCallback(pendingVariant->primPath, pendingVariant->variantSetName, pendingVariant->variant);
        } else if (pendingVariant->index < m_variantSets.size()) {
            m_variantSets[pendingVariant->index].currentSelection = pendingVariant->variant;
        }
    }
}

void ImGuiUI::renderGIControls() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - 380.0f, viewport->WorkPos.y + 32.0f),
                            ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(370.0f, 540.0f), ImGuiCond_FirstUseEver);

    if (ImGui::Begin("Lumen GI Controls", &m_showGIControls)) {
        // --- Section 1: Global Illumination ---
        if (ImGui::CollapsingHeader("Lumen GI & OpenPBR", ImGuiTreeNodeFlags_DefaultOpen)) {
            bool changed = false;

            if (!m_rayTracingSupported) {
                ImGui::BeginDisabled();
            }
            bool useRT = !m_giSettings.forceDisableRT;
            if (ImGui::Checkbox("Hardware Ray Tracing", &useRT)) {
                m_giSettings.forceDisableRT = !useRT;
                changed = true;
            }
            if (!m_rayTracingSupported) {
                ImGui::EndDisabled();
            }

            if (ImGui::Checkbox("Screen-Space GI / SSR", &m_giSettings.enableSSGI)) {
                changed = true;
            }
            if (ImGui::Checkbox("World Surface Cache", &m_giSettings.enableSurfaceCache)) {
                changed = true;
            }
            if (ImGui::Checkbox("Spatiotemporal Denoiser", &m_giSettings.enableDenoise)) {
                changed = true;
            }

            ImGui::Separator();

            if (ImGui::SliderFloat("Exposure", &m_giSettings.exposure, 0.1f, 4.0f, "%.2f",
                                   ImGuiSliderFlags_AlwaysClamp)) {
                m_giSettings.exposure =
                    std::isfinite(m_giSettings.exposure) ? std::clamp(m_giSettings.exposure, 0.1f, 4.0f) : 1.0f;
                changed = true;
            }
            if (ImGui::SliderFloat("GI Intensity", &m_giSettings.giIntensity, 0.0f, 3.0f, "%.2f",
                                   ImGuiSliderFlags_AlwaysClamp)) {
                m_giSettings.giIntensity =
                    std::isfinite(m_giSettings.giIntensity) ? std::clamp(m_giSettings.giIntensity, 0.0f, 3.0f) : 1.0f;
                changed = true;
            }

            int bounces = std::clamp(static_cast<int>(m_giSettings.giBounceCount), 0, 4);
            if (ImGui::SliderInt("GI Bounces", &bounces, 0, 4, "%d", ImGuiSliderFlags_AlwaysClamp)) {
                bounces = std::clamp(bounces, 0, 4);
                m_giSettings.giBounceCount = static_cast<uint32_t>(bounces);
                changed = true;
            }

            int rpp = std::clamp(static_cast<int>(m_giSettings.raysPerPixel), 1, 4);
            if (ImGui::SliderInt("Rays / Pixel", &rpp, 1, 4, "%d", ImGuiSliderFlags_AlwaysClamp)) {
                rpp = std::clamp(rpp, 1, 4);
                m_giSettings.raysPerPixel = static_cast<uint32_t>(rpp);
                changed = true;
            }

            if (ImGui::SliderFloat("Temporal Alpha", &m_giSettings.temporalBlendAlpha, 0.02f, 0.50f, "%.2f",
                                   ImGuiSliderFlags_AlwaysClamp)) {
                m_giSettings.temporalBlendAlpha = std::isfinite(m_giSettings.temporalBlendAlpha)
                                                      ? std::clamp(m_giSettings.temporalBlendAlpha, 0.02f, 0.50f)
                                                      : 0.06f;
                changed = true;
            }

            if (changed && m_giSettingsCallback) {
                m_giSettingsCallback(m_giSettings);
            }
        }

        // --- Section 2: Temporal Super-Resolution Upscaling ---
        if (ImGui::CollapsingHeader("Temporal Upscaling (TAAU + RCAS)", ImGuiTreeNodeFlags_DefaultOpen)) {
            bool upChanged = false;

            std::array<UpscalerBackend, 5> availableBackends{};
            std::array<const char*, 5> backendLabels{};
            size_t backendCount = 0;
            availableBackends[backendCount] = UpscalerBackend::None;
            backendLabels[backendCount++] = "Off (Native)";
            availableBackends[backendCount] = UpscalerBackend::BuiltinTAAU;
            backendLabels[backendCount++] = "Builtin TAAU";
            constexpr std::array<UpscalerBackend, 3> optionalBackends = {
                UpscalerBackend::DLSS,
                UpscalerBackend::FSR,
                UpscalerBackend::XeSS,
            };
            for (UpscalerBackend candidate : optionalBackends) {
                if ((TemporalUpscaler::isBackendAvailable(candidate) || m_upscalerConfig.backend == candidate) &&
                    backendCount < availableBackends.size()) {
                    availableBackends[backendCount] = candidate;
                    backendLabels[backendCount++] = TemporalUpscaler::getBackendName(candidate);
                }
            }
            int backendIdx = 0;
            for (size_t i = 0; i < backendCount; ++i) {
                if (availableBackends[i] == m_upscalerConfig.backend) {
                    backendIdx = static_cast<int>(i);
                    break;
                }
            }
            if (ImGui::Combo("Upscaler", &backendIdx, backendLabels.data(), static_cast<int>(backendCount))) {
                const size_t idx = static_cast<size_t>(std::clamp(backendIdx, 0, static_cast<int>(backendCount) - 1));
                m_upscalerConfig.backend = availableBackends[idx];
                upChanged = true;
            }

            // Render scale presets (50% / 67% / 75% / 100%)
            const float scales[4] = {0.50f, 0.67f, 0.75f, 1.00f};
            const char* scaleLabels[4] = {"50% (Performance)", "67% (Quality)", "75% (Ultra Quality)",
                                          "100% (Native TAA)"};
            int scaleIdx = 3;
            float bestDiff = 1e9f;
            for (int i = 0; i < 4; ++i) {
                const float d = std::abs(m_upscalerConfig.renderScale - scales[i]);
                if (d < bestDiff) {
                    bestDiff = d;
                    scaleIdx = i;
                }
            }
            if (ImGui::Combo("Render Scale", &scaleIdx, scaleLabels, 4)) {
                m_upscalerConfig.renderScale = scales[scaleIdx];
                upChanged = true;
            }

            if (ImGui::Checkbox("RCAS Sharpening", &m_upscalerConfig.enableRCAS)) {
                upChanged = true;
            }
            if (ImGui::SliderFloat("RCAS Sharpness", &m_upscalerConfig.sharpness, 0.0f, 1.0f, "%.2f",
                                   ImGuiSliderFlags_AlwaysClamp)) {
                m_upscalerConfig.sharpness = std::isfinite(m_upscalerConfig.sharpness)
                                                 ? std::clamp(m_upscalerConfig.sharpness, 0.0f, 1.0f)
                                                 : 0.25f;
                upChanged = true;
            }

            if (m_telemetry.displayWidth > 0u && m_telemetry.displayHeight > 0u) {
                const float effScale = static_cast<float>(m_telemetry.renderWidth) /
                                       static_cast<float>(std::max(m_telemetry.displayWidth, 1u));
                const float expectedEffScale = TemporalUpscaler::computeEffectiveRenderScale(
                    m_telemetry.displayWidth, m_telemetry.displayHeight, m_upscalerConfig.renderScale);
                if (m_upscalerConfig.backend != UpscalerBackend::None &&
                    expectedEffScale > m_upscalerConfig.renderScale + 0.02f && effScale >= expectedEffScale - 0.02f) {
                    ImGui::TextDisabled("Internal: %ux%u -> Display: %ux%u (floor %.0f%%)", m_telemetry.renderWidth,
                                        m_telemetry.renderHeight, m_telemetry.displayWidth, m_telemetry.displayHeight,
                                        effScale * 100.0f);
                } else {
                    ImGui::TextDisabled("Internal: %ux%u -> Display: %ux%u", m_telemetry.renderWidth,
                                        m_telemetry.renderHeight, m_telemetry.displayWidth, m_telemetry.displayHeight);
                }
            }

            ImGui::TextDisabled("Optional Hooks: DLSS=%s | FSR=%s | XeSS=%s",
                                TemporalUpscaler::isBackendAvailable(UpscalerBackend::DLSS) ? "Ready" : "Off",
                                TemporalUpscaler::isBackendAvailable(UpscalerBackend::FSR) ? "Ready" : "Off",
                                TemporalUpscaler::isBackendAvailable(UpscalerBackend::XeSS) ? "Ready" : "Off");

            if (upChanged && m_upscalerConfigCallback) {
                m_upscalerConfigCallback(m_upscalerConfig);
            }
        }

        // --- Section 3: GPU Pipeline & Hot-Reload Controls ---
        if (ImGui::CollapsingHeader("GPU Scalability & Hot-Reload", ImGuiTreeNodeFlags_DefaultOpen)) {
            if (ImGui::Checkbox("GPU Frustum Culling (IndirectCount)", &m_gpuCullingEnabled)) {
                if (m_gpuCullingCallback) {
                    m_gpuCullingCallback(m_gpuCullingEnabled);
                }
            }

            if (ImGui::Checkbox("GPU Compute Skinning (+ BLAS Refit)", &m_gpuSkinningEnabled)) {
                if (m_gpuSkinningCallback) {
                    m_gpuSkinningCallback(m_gpuSkinningEnabled);
                }
            }

            if (ImGui::Checkbox("MaterialX Live G-Buffer Shaders", &m_mtlxLiveShadersEnabled)) {
                if (m_mtlxLiveShadersCallback) {
                    m_mtlxLiveShadersCallback(m_mtlxLiveShadersEnabled);
                }
            }

            if (ImGui::Checkbox("Volumetric 3D Raymarching", &m_volumetricsEnabled)) {
                if (m_volumetricsCallback) {
                    m_volumetricsCallback(m_volumetricsEnabled);
                }
            }

            if (ImGui::Checkbox("Async Compute Queue", &m_asyncComputeEnabled)) {
                if (m_asyncComputeCallback) {
                    m_asyncComputeCallback(m_asyncComputeEnabled);
                }
            }
            ImGui::SameLine();
            ImGui::TextDisabled("(%s)", m_telemetry.dedicatedAsyncCompute ? "Dedicated" : "Shared");

            if (ImGui::Checkbox("Multi-Threaded Recording", &m_mtRecordingEnabled)) {
                if (m_mtRecordingCallback) {
                    m_mtRecordingCallback(m_mtRecordingEnabled);
                }
            }
            ImGui::SameLine();
            ImGui::TextDisabled("(%u workers)", m_telemetry.recorderWorkerCount);

            ImGui::Separator();

            if (ImGui::Checkbox("Live Shader Hot-Reload Watcher", &m_shaderHotReloadEnabled)) {
                if (m_shaderHotReloadCallback) {
                    m_shaderHotReloadCallback(m_shaderHotReloadEnabled);
                }
            }
            if (ImGui::Button("Reload Shaders Now")) {
                if (m_manualShaderReloadCallback) {
                    m_manualShaderReloadCallback();
                }
            }
            ImGui::SameLine();
            ImGui::TextDisabled("(%u) %s", m_telemetry.shaderReloadCount, m_telemetry.shaderReloadStatus.c_str());
        }

        // --- Section 4: Ray Tracer & Path Tracer (Phase 1 + 2A) ---
        if (ImGui::CollapsingHeader("Ray Tracer & Path Tracer (RT / PT)", ImGuiTreeNodeFlags_DefaultOpen)) {
            bool rtPtChanged = false;

            const RenderMode modeChoices[6] = {
                RenderMode::LumenGI, RenderMode::RayTracer, RenderMode::PathTracer,
                RenderMode::OpenPBR, RenderMode::Solid,     RenderMode::Wireframe,
            };
            const char* modeLabels[6] = {
                "Lumen GI (Hybrid RT)",
                "Ray Tracer (HW RT)",
                "Path Tracer (Unbiased PT)",
                "OpenPBR (Direct + Env)",
                "Solid",
                "Wireframe",
            };
            int activeModeIdx = 0;
            for (int i = 0; i < 6; ++i) {
                if (modeChoices[i] == m_giSettings.renderMode) {
                    activeModeIdx = i;
                    break;
                }
            }
            if (ImGui::Combo("Lighting Gear", &activeModeIdx, modeLabels, 6)) {
                const RenderMode nextMode = modeChoices[std::clamp(activeModeIdx, 0, 5)];
                const bool prevWireframe = m_wireframeMode;
                setRenderMode(nextMode);
                if (m_wireframeCallback && prevWireframe != m_wireframeMode) {
                    m_wireframeCallback(m_wireframeMode);
                }
                if (m_renderModeCallback) {
                    m_renderModeCallback(m_giSettings.renderMode);
                }
            }

            int rtBounces = std::clamp(static_cast<int>(m_giSettings.rtMaxBounces), 1, 16);
            if (ImGui::SliderInt("RT Max Bounces", &rtBounces, 1, 16, "%d", ImGuiSliderFlags_AlwaysClamp)) {
                m_giSettings.rtMaxBounces = static_cast<uint32_t>(std::clamp(rtBounces, 1, 16));
                rtPtChanged = true;
            }

            int rtAoSamples = std::clamp(static_cast<int>(m_giSettings.rtAoSamples), 1, 8);
            if (ImGui::SliderInt("RT AO Samples", &rtAoSamples, 1, 8, "%d", ImGuiSliderFlags_AlwaysClamp)) {
                m_giSettings.rtAoSamples = static_cast<uint32_t>(std::clamp(rtAoSamples, 1, 8));
                rtPtChanged = true;
            }

            ImGui::Separator();

            int ptBounces = std::clamp(static_cast<int>(m_giSettings.ptMaxBounces), 1, 32);
            if (ImGui::SliderInt("PT Max Bounces", &ptBounces, 1, 32, "%d", ImGuiSliderFlags_AlwaysClamp)) {
                m_giSettings.ptMaxBounces = static_cast<uint32_t>(std::clamp(ptBounces, 1, 32));
                rtPtChanged = true;
            }

            int ptSpp = std::clamp(static_cast<int>(m_giSettings.ptSamplesPerFrame), 1, 16);
            if (ImGui::SliderInt("PT Samples / Frame", &ptSpp, 1, 16, "%d", ImGuiSliderFlags_AlwaysClamp)) {
                m_giSettings.ptSamplesPerFrame = static_cast<uint32_t>(std::clamp(ptSpp, 1, 16));
                rtPtChanged = true;
            }

            int maxSamples = std::clamp(static_cast<int>(m_giSettings.maxAccumulatedSamples), 0, 4096);
            if (ImGui::SliderInt("PT Thermal Cap (SPP)", &maxSamples, 0, 4096, maxSamples == 0 ? "Uncapped" : "%d SPP",
                                 ImGuiSliderFlags_AlwaysClamp)) {
                m_giSettings.maxAccumulatedSamples = static_cast<uint32_t>(std::max(maxSamples, 0));
                rtPtChanged = true;
            }

            if (ImGui::Checkbox("PT Russian Roulette", &m_giSettings.ptEnableRussianRoulette)) {
                rtPtChanged = true;
            }

            if (!m_giStats.hardwareSERSupported) {
                ImGui::BeginDisabled();
            }
            if (ImGui::Checkbox("PT Hardware SER (.rgen)", &m_giSettings.ptUseHardwareSER)) {
                rtPtChanged = true;
            }
            if (!m_giStats.hardwareSERSupported) {
                ImGui::EndDisabled();
            }
            ImGui::SameLine();
            ImGui::TextDisabled("(%s)", m_giStats.hardwareSERActive
                                            ? "Active"
                                            : (m_giStats.hardwareSERSupported ? "Ready" : "Compute Fallback"));

            const char* denoiserLabels[2] = {"MIT SVGF / A-Trous", "Off (Raw Unbiased)"};
            int denoiserIdx = (m_giSettings.ptDenoiserMode == PathDenoiserMode::Off) ? 1 : 0;
            if (ImGui::Combo("PT Live Denoiser", &denoiserIdx, denoiserLabels, 2)) {
                m_giSettings.ptDenoiserMode = (denoiserIdx == 1) ? PathDenoiserMode::Off : PathDenoiserMode::SvgfAtrous;
                rtPtChanged = true;
            }

            if (m_giSettings.renderMode == RenderMode::PathTracer) {
                const uint32_t cap = m_giStats.ptMaxAccumulatedSamples;
                const float frac =
                    (cap > 0u)
                        ? std::clamp(static_cast<float>(m_giStats.ptAccumulatedSamples) / static_cast<float>(cap), 0.0f,
                                     1.0f)
                        : 1.0f;
                char overlay[96]{};
                if (m_giStats.ptConvergedIdle) {
                    std::snprintf(overlay, sizeof(overlay), "[CONVERGED IDLE] %u / %u SPP",
                                  m_giStats.ptAccumulatedSamples, cap);
                } else if (cap > 0u) {
                    std::snprintf(overlay, sizeof(overlay), "%u / %u SPP", m_giStats.ptAccumulatedSamples, cap);
                } else {
                    std::snprintf(overlay, sizeof(overlay), "%u SPP (Uncapped)", m_giStats.ptAccumulatedSamples);
                }
                ImGui::ProgressBar(frac, ImVec2(-1.0f, 0.0f), overlay);
            }

            if (ImGui::Button("Reset Accumulation")) {
                if (m_resetAccumulationCallback) {
                    m_resetAccumulationCallback();
                }
            }

            if (rtPtChanged && m_giSettingsCallback) {
                m_giSettingsCallback(m_giSettings);
            }
        }
    }
    ImGui::End();
}

void ImGuiUI::renderHierarchyNodeRecursive(int32_t nodeIdx, int depth, PendingOutlinerActions& pending) {
    if (nodeIdx < 0 || static_cast<size_t>(nodeIdx) >= m_hierarchy.size()) {
        return;
    }

    const SceneHierarchyNode& node = m_hierarchy[static_cast<size_t>(nodeIdx)];
    const PrimSelectionSummary summary = m_selection.getPrimSummary(node.primPath);
    ImGui::PushID(nodeIdx);

    bool vis = node.visible;
    if (ImGui::Checkbox("##vis", &vis)) {
        pending.hasVisibilityToggle = true;
        pending.visibilityPrimPath = node.primPath;
        pending.visibilityValue = vis;
    }
    ImGui::SameLine();

    ImGuiTreeNodeFlags flags =
        ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick | ImGuiTreeNodeFlags_SpanAvailWidth;
    if (node.childrenIndices.empty()) {
        flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;
    }
    if (summary.isAnySelected()) {
        flags |= ImGuiTreeNodeFlags_Selected;
    }
    if (depth < m_outlinerDefaultExpandDepth) {
        flags |= ImGuiTreeNodeFlags_DefaultOpen;
    }

    // One-shot expand of collapsed ancestors when selection is driven from viewport / CLI / undo.
    // Uses ImGuiCond_Always so previously user-collapsed branches cleanly re-open!
    if (m_pendingOutlinerReveal && m_selection.isAncestorOfPrimary(node.primPath)) {
        ImGui::SetNextItemOpen(true, ImGuiCond_Always);
    }

    int pushedHeaderColors = 0;
    if (summary.containsPrimary) {
        ImGui::PushStyleColor(ImGuiCol_Header, makeUiColorVec4(0.95f, 0.45f, 0.12f, 0.42f, m_linearizeColors));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, makeUiColorVec4(0.98f, 0.50f, 0.16f, 0.56f, m_linearizeColors));
        ImGui::PushStyleColor(ImGuiCol_HeaderActive, makeUiColorVec4(1.00f, 0.54f, 0.18f, 0.68f, m_linearizeColors));
        pushedHeaderColors = 3;
    } else if (summary.isAnySelected()) {
        ImGui::PushStyleColor(ImGuiCol_Header, makeUiColorVec4(0.22f, 0.74f, 0.97f, 0.34f, m_linearizeColors));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, makeUiColorVec4(0.26f, 0.78f, 0.99f, 0.48f, m_linearizeColors));
        ImGui::PushStyleColor(ImGuiCol_HeaderActive, makeUiColorVec4(0.30f, 0.82f, 1.00f, 0.60f, m_linearizeColors));
        pushedHeaderColors = 3;
    }

    const char* label = node.name.empty() ? node.primPath.c_str() : node.name.c_str();
    const bool opened = ImGui::TreeNodeEx("##node", flags, "%s", label);

    if (pushedHeaderColors > 0) {
        ImGui::PopStyleColor(pushedHeaderColors);
    }

    if (m_pendingOutlinerReveal && node.primPath == m_selection.primaryPrimPath()) {
        ImGui::SetScrollHereY(0.5f);
    }

    if (ImGui::IsItemClicked(ImGuiMouseButton_Left) && !ImGui::IsItemToggledOpen()) {
        const ImGuiIO& io = ImGui::GetIO();
        pending.hasSelect = true;
        pending.selectItem = SelectionItem{node.primPath, -1};
        if (io.KeyCtrl) {
            pending.selectOp = SelectionOp::Toggle;
        } else if (io.KeyShift) {
            pending.selectOp = SelectionOp::Add;
        } else {
            pending.selectOp = SelectionOp::Replace;
        }
    }
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        pending.hasSelect = true;
        pending.selectItem = SelectionItem{node.primPath, -1};
        pending.selectOp = SelectionOp::Replace;
        pending.hasFrameSelection = true;
    }

    if (!node.typeName.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("[%s]", node.typeName.c_str());
    }

    if (summary.pointInstanceCount > 0u) {
        const std::string badge = formatPrimBadge(summary);
        ImGui::SameLine();
        const ImVec4 badgeColor = summary.containsPrimary
                                      ? makeUiColorVec4(1.00f, 0.56f, 0.18f, 1.0f, m_linearizeColors)
                                      : makeUiColorVec4(0.32f, 0.80f, 0.99f, 1.0f, m_linearizeColors);
        ImGui::TextColored(badgeColor, "%s", badge.c_str());
    }

    if (opened && !node.childrenIndices.empty()) {
        for (int32_t childIdx : node.childrenIndices) {
            renderHierarchyNodeRecursive(childIdx, depth + 1, pending);
        }
        ImGui::TreePop();
    }

    ImGui::PopID();
}

void ImGuiUI::renderSceneOutliner() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + 10.0f, viewport->WorkPos.y + 318.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(320.0f, 360.0f), ImGuiCond_FirstUseEver);

    PendingOutlinerActions pending{};

    if (ImGui::Begin("Scene Outliner", &m_showOutliner)) {
        ImGui::Text("Prims: %zu", m_hierarchy.size());
        if (!m_selection.empty()) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Frame (F)")) {
                pending.hasFrameSelection = true;
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Clear")) {
                pending.hasClearSelection = true;
            }
            const std::string summaryLine = formatSelectionSummary();
            ImGui::TextDisabled("%s", summaryLine.c_str());
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", summaryLine.c_str());
            }
        }
        ImGui::Separator();

        if (ImGui::BeginChild("##OutlinerTree", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None)) {
            if (m_hierarchy.empty()) {
                ImGui::TextDisabled("No USD hierarchy loaded.");
            } else {
                for (size_t i = 0; i < m_hierarchy.size(); ++i) {
                    if (m_hierarchy[i].parentIndex < 0) {
                        renderHierarchyNodeRecursive(static_cast<int32_t>(i), 0, pending);
                    }
                }
                m_pendingOutlinerReveal = false;
            }
        }
        ImGui::EndChild();
    }
    ImGui::End();

    // Dispatch deferred outliner callbacks strictly AFTER m_hierarchy traversal completes
    // so re-entrant refreshSceneUIState() -> setHierarchy() cannot invalidate references.
    if (pending.hasClearSelection) {
        if (m_clearSelectionCallback) {
            m_clearSelectionCallback();
        } else {
            m_selection.clear();
            if (m_primSelectCallback) {
                m_primSelectCallback({});
            }
        }
    } else if (pending.hasSelect) {
        if (m_selectionSelectCallback) {
            m_selectionSelectCallback(pending.selectItem, pending.selectOp);
        } else {
            m_selection.apply(pending.selectOp, pending.selectItem);
            if (m_primSelectCallback) {
                m_primSelectCallback(m_selection.primaryPrimPath());
            }
        }
    }

    if (pending.hasVisibilityToggle && m_primVisibilityCallback) {
        m_primVisibilityCallback(pending.visibilityPrimPath, pending.visibilityValue);
    }

    if (pending.hasFrameSelection) {
        if (m_frameSelectionCallback) {
            m_frameSelectionCallback();
        } else if (pending.hasFrameBounds && m_frameBoundsCallback) {
            m_frameBoundsCallback(pending.frameBounds);
        } else if (m_resetCameraCallback) {
            m_resetCameraCallback();
        }
    } else if (pending.hasFrameBounds) {
        if (m_frameBoundsCallback) {
            m_frameBoundsCallback(pending.frameBounds);
        }
    } else if (pending.hasResetCamera) {
        if (m_resetCameraCallback) {
            m_resetCameraCallback();
        }
    }
}

void ImGuiUI::renderJointNodeRecursive(const SkeletonInspectorData& skel,
                                       const std::vector<std::vector<uint32_t>>& children, uint32_t jointIdx) {
    if (jointIdx >= skel.jointNames.size()) {
        return;
    }

    ImGui::PushID(static_cast<int>(jointIdx));
    ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth;
    if (children[jointIdx].empty()) {
        flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;
    } else if (jointIdx < 2u) {
        flags |= ImGuiTreeNodeFlags_DefaultOpen;
    }

    glm::vec3 worldPos(0.0f);
    if (jointIdx < skel.animatedWorldTransforms.size()) {
        worldPos = glm::vec3(skel.animatedWorldTransforms[jointIdx][3]);
    }

    const bool opened = ImGui::TreeNodeEx("##joint", flags, "[%u] %s  (%.2f, %.2f, %.2f)", jointIdx,
                                          skel.jointNames[jointIdx].c_str(), worldPos.x, worldPos.y, worldPos.z);

    if (opened && !children[jointIdx].empty()) {
        for (uint32_t child : children[jointIdx]) {
            renderJointNodeRecursive(skel, children, child);
        }
        ImGui::TreePop();
    }
    ImGui::PopID();
}

void ImGuiUI::renderSkeletonInspector() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + 340.0f, viewport->WorkPos.y + 32.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(360.0f, 380.0f), ImGuiCond_FirstUseEver);

    if (ImGui::Begin("Skeleton Inspector", &m_showSkeletonInspector)) {
        if (ImGui::Checkbox("GPU Compute Skinning (+ In-Place BLAS Refit)", &m_gpuSkinningEnabled)) {
            if (m_gpuSkinningCallback) {
                m_gpuSkinningCallback(m_gpuSkinningEnabled);
            }
        }
        ImGui::TextDisabled("Mode: %s", m_gpuSkinningEnabled ? "GPU Compute LBS + BLAS Refit" : "CPU UsdSkel LBS");
        ImGui::Separator();

        if (m_skeletons.empty()) {
            ImGui::TextDisabled("No UsdSkel skeletons in current scene.");
        } else {
            for (size_t s = 0; s < m_skeletons.size(); ++s) {
                const auto& skel = m_skeletons[s];
                const auto& cache = m_cachedSkeletonTrees[s];
                ImGui::PushID(static_cast<int>(s));
                if (ImGui::CollapsingHeader(cache.headerLabel.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
                    ImGui::TextDisabled("Path: %s", skel.skeletonPath.c_str());
                    for (uint32_t rootIdx : cache.roots) {
                        renderJointNodeRecursive(skel, cache.children, rootIdx);
                    }
                }
                ImGui::PopID();
            }
        }
    }
    ImGui::End();
}

void ImGuiUI::renderGpuProfiler() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const ImVec2 profilerPos =
        (viewport->WorkSize.y >= 1020.0f)
            ? ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - 380.0f, viewport->WorkPos.y + 584.0f)
            : ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - 760.0f, viewport->WorkPos.y + 32.0f);
    ImGui::SetNextWindowPos(profilerPos, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(370.0f, 428.0f), ImGuiCond_FirstUseEver);

    if (ImGui::Begin("GPU Profiler & Telemetry", &m_showGpuProfiler)) {
        if (!m_gpuDeviceName.empty()) {
            ImGui::Text("GPU: %s", m_gpuDeviceName.c_str());
        }
        ImGui::Text("Total GPU Frame: %.3f ms", m_telemetry.totalGpuMs);
        if (!m_telemetry.profilerSupported) {
            ImGui::TextDisabled("(GPU timestamp queries unsupported on this queue)");
        }
        ImGui::Separator();

        if (ImGui::BeginTable("GpuPassTable", 3, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("Pass", ImGuiTableColumnFlags_WidthFixed, 110.0f);
            ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, 72.0f);
            ImGui::TableSetupColumn("Share", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();

            const double denom = std::max(m_telemetry.totalGpuMs, 1e-4);
            for (const auto& timing : m_telemetry.passTimings) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(timing.name.c_str());

                ImGui::TableSetColumnIndex(1);
                ImGui::Text("%.3f ms", timing.durationMs);

                ImGui::TableSetColumnIndex(2);
                const float frac = static_cast<float>(std::clamp(timing.durationMs / denom, 0.0, 1.0));
                ImGui::ProgressBar(frac, ImVec2(-1.0f, 0.0f));
            }
            ImGui::EndTable();
        }

        ImGui::Separator();
        ImGui::Text("GPU Frustum Culling (%s):", m_gpuCullingEnabled ? "ON" : "OFF");
        ImGui::Text("  Visible: %u / %u (Culled: %u)", m_telemetry.cullStats.visibleInstances,
                    m_telemetry.cullStats.totalInstances, m_telemetry.cullStats.culledInstances);

        ImGui::Separator();
        const double vramUsedMiB = static_cast<double>(m_telemetry.textureResidency.vramUsageBytes) / (1024.0 * 1024.0);
        const double vramBudgetMiB =
            static_cast<double>(m_telemetry.textureResidency.vramBudgetBytes) / (1024.0 * 1024.0);
        ImGui::Text("Texture VRAM Residency:");
        ImGui::Text("  %.2f / %.0f MiB (%u resident, %u mips dropped)", vramUsedMiB, vramBudgetMiB,
                    m_telemetry.textureResidency.residentTextureCount, m_telemetry.textureResidency.droppedMipLevels);

        ImGui::Separator();
        ImGui::Text("Hardware RT: %s | HW SER: %s",
                    !m_rayTracingSupported ? "Unavailable" : (m_giStats.rtActive ? "Active (RTX)" : "Fallback"),
                    m_giStats.hardwareSERActive ? "Active"
                                                : (m_giStats.hardwareSERSupported ? "Supported" : "Compute"));
        if (m_giStats.blasUncompactedBytes > 0u && m_giStats.compactedBlasCount > 0u) {
            const double origMiB = static_cast<double>(m_giStats.blasUncompactedBytes) / (1024.0 * 1024.0);
            const double compMiB = static_cast<double>(m_giStats.blasCompactedBytes) / (1024.0 * 1024.0);
            const double savedPct =
                100.0 * (1.0 - (static_cast<double>(m_giStats.blasCompactedBytes) /
                                static_cast<double>(std::max<uint64_t>(m_giStats.blasUncompactedBytes, 1ull))));
            ImGui::Text("BLAS Compact: %.2f -> %.2f MiB (%.1f%% saved, %u)", origMiB, compMiB, savedPct,
                        m_giStats.compactedBlasCount);
        }
        const double modePoolMiB = static_cast<double>(m_giStats.modeExclusiveVramBytes) / (1024.0 * 1024.0);
        ImGui::Text("Mode Pool VRAM: %.2f MiB | Emissive Tris: %u | Env CDF: %s", modePoolMiB,
                    m_giStats.emissiveTriangleCount, m_giStats.envCdfActive ? "ON" : "OFF");
        if (m_giSettings.renderMode == RenderMode::PathTracer) {
            ImGui::Text("PT Progress: %u / %u SPP %s", m_giStats.ptAccumulatedSamples,
                        m_giStats.ptMaxAccumulatedSamples, m_giStats.ptConvergedIdle ? "[CONVERGED IDLE]" : "");
        }
        ImGui::Text("Async Compute: %s (%s queue)", m_asyncComputeEnabled ? "ON" : "OFF",
                    m_telemetry.dedicatedAsyncCompute ? "Dedicated" : "Shared");
        ImGui::Text("MT Recording: %s (%u workers)", m_mtRecordingEnabled ? "ON" : "OFF",
                    m_telemetry.recorderWorkerCount);
        ImGui::Text("Volumes: %u (%s) | Upscaler: %s", m_telemetry.volumeCount, m_volumetricsEnabled ? "ON" : "OFF",
                    TemporalUpscaler::getBackendName(m_upscalerConfig.backend));
    }
    ImGui::End();
}

void ImGuiUI::renderFileLoader() {
    if (!m_showFileLoader) {
        closeFileDialogIfOpen();
        return;
    }

    ImGui::SetNextWindowSize(ImVec2(600.0f, 400.0f), ImGuiCond_FirstUseEver);
    const ImGuiWindowFlags windowFlags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

    std::string pendingLoadPath;
    const bool wasOpen = m_showFileLoader;

    if (ImGui::Begin("Open USD / MaterialX File", &m_showFileLoader, windowFlags)) {
        ImGui::Text("Select a USD or MaterialX file to load:");
        ImGui::Spacing();

        ImGui::Text("File Path:");
        ImGui::SameLine();
        if (ImGui::Button("Browse...")) {
            IGFD::FileDialogConfig config;
            config.path = ".";
            IGFD::FileDialog::Instance()->OpenDialog(kUsdFileDialogKey, "Choose USD / MaterialX File", kUsdFileFilter,
                                                     config);
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputText("##FilePath", m_filePathBuffer, sizeof(m_filePathBuffer), ImGuiInputTextFlags_None);

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        ImGui::Text("Recent Files:");
        if (ImGui::BeginChild("RecentFiles", ImVec2(0.0f, 180.0f), ImGuiChildFlags_Borders)) {
            if (m_recentFiles.empty()) {
                ImGui::TextDisabled("No recent files");
            } else {
                for (const auto& recent : m_recentFiles) {
                    if (ImGui::Selectable(recent.c_str(), recent == m_currentFile)) {
                        copyPathToBuffer(recent);
                    }
                }
            }
        }
        ImGui::EndChild();

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        ImGui::SetCursorPosX(std::max(10.0f, ImGui::GetWindowWidth() - 185.0f));
        if (ImGui::Button("Load", ImVec2(80.0f, 0.0f))) {
            const std::string path(m_filePathBuffer);
            if (!path.empty()) {
                pendingLoadPath = path;
                m_showFileLoader = false;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(80.0f, 0.0f))) {
            m_showFileLoader = false;
        }
    }
    ImGui::End();

    if (wasOpen && !m_showFileLoader) {
        closeFileDialogIfOpen();
    } else if (IGFD::FileDialog::Instance()->Display(kUsdFileDialogKey, ImGuiWindowFlags_NoCollapse,
                                                     ImVec2(640.0f, 420.0f))) {
        if (IGFD::FileDialog::Instance()->IsOk()) {
            const std::string selectedPath = IGFD::FileDialog::Instance()->GetFilePathName();
            copyPathToBuffer(selectedPath);
        }
        IGFD::FileDialog::Instance()->Close();
    }

    if (!pendingLoadPath.empty()) {
        if (m_loadFileCallback) {
            m_loadFileCallback(pendingLoadPath);
        } else {
            setCurrentFile(pendingLoadPath);
        }
        SPDLOG_INFO("Requested load of asset: {}", pendingLoadPath);
    }
}

void ImGuiUI::renderPlaybackControls() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    if (!viewport) {
        return;
    }
    const float dpiScale = (ImGui::GetStyle().FontScaleDpi > 0.1f) ? ImGui::GetStyle().FontScaleDpi : 1.0f;
    const bool compactViewport = isCompactViewportSize(viewport->Size.x, viewport->Size.y, dpiScale);

    int pushedStyleVars = 0;
    if (compactViewport) {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f * dpiScale, 4.0f * dpiScale));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f * dpiScale, 2.0f * dpiScale));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.0f * dpiScale, 4.0f * dpiScale));
        pushedStyleVars = 3;
    }

    const ImGuiStyle& style = ImGui::GetStyle();
    const float bottomMargin = (compactViewport ? 6.0f : 16.0f) * dpiScale;
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y - bottomMargin),
                            ImGuiCond_Always, ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImVec2(viewport->WorkSize.x, viewport->WorkSize.y));
    ImGui::SetNextWindowBgAlpha(compactViewport ? 0.68f : 0.78f);

    ImVec2 buttonSize =
        compactViewport ? ImVec2(28.0f * dpiScale, 20.0f * dpiScale) : ImVec2(38.0f * dpiScale, 28.0f * dpiScale);
    float speedWidth = (compactViewport ? 54.0f : 70.0f) * dpiScale;
    const float loopWidth = ImGui::GetFrameHeight() + style.ItemInnerSpacing.x + ImGui::CalcTextSize("Loop").x;
    const float overheadWidth = 5.0f * style.ItemSpacing.x + 2.0f * style.WindowPadding.x;

    float sliderWidth = 0.0f;
    if (compactViewport) {
        const float availableW = std::max(1.0f, viewport->WorkSize.x - 8.0f);
        const float targetBarWidth = std::min(400.0f * dpiScale, availableW);
        const float minDesiredSliderW = 48.0f * dpiScale;
        const float desiredCompressible = 3.0f * buttonSize.x + speedWidth + minDesiredSliderW;
        const float nonCompressible = loopWidth + overheadWidth;
        if (desiredCompressible + nonCompressible > availableW && desiredCompressible > 1.0f) {
            const float budget = std::max(0.0f, availableW - nonCompressible);
            const float fitScale = std::clamp(budget / desiredCompressible, 0.35f, 1.0f);
            buttonSize.x = std::max(18.0f, std::floor(buttonSize.x * fitScale));
            speedWidth = std::max(34.0f, std::floor(speedWidth * fitScale));
        }
        const float fixedControlsWidth = 3.0f * buttonSize.x + speedWidth + loopWidth + overheadWidth;
        const float remainingW = std::max(12.0f, targetBarWidth - fixedControlsWidth);
        const float minSliderW = std::min(64.0f * dpiScale, remainingW);
        const float maxSliderW = std::max(minSliderW, 160.0f * dpiScale);
        sliderWidth = std::clamp(targetBarWidth - fixedControlsWidth, minSliderW, maxSliderW);
    } else {
        const float fixedControlsWidth = 3.0f * buttonSize.x + speedWidth + loopWidth + overheadWidth;
        const float maxBarWidth = std::max(260.0f * dpiScale, viewport->WorkSize.x - 16.0f);
        const float targetBarWidth = std::min(560.0f * dpiScale, maxBarWidth);
        sliderWidth = std::clamp(targetBarWidth - fixedControlsWidth, 80.0f * dpiScale, 220.0f * dpiScale);
    }

    const ImGuiWindowFlags windowFlags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoNavFocus | ImGuiWindowFlags_NoNavInputs;

    if (ImGui::Begin("PlaybackControls", nullptr, windowFlags)) {
        const char* playIcon = m_playing ? "||" : ">";
        if (ImGui::Button(playIcon, buttonSize)) {
            if (m_playPauseCallback) {
                m_playPauseCallback();
            } else {
                m_playing = !m_playing;
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", m_playing ? "Pause (Space)" : "Play (Space)");
        }

        ImGui::SameLine();

        if (ImGui::Button("<<", buttonSize)) {
            if (m_stepFrameCallback) {
                m_stepFrameCallback(-1);
            } else {
                m_currentFrame = std::max(m_startFrame, m_currentFrame - 1.0f);
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Previous Frame (Left)");
        }

        ImGui::SameLine();

        ImGui::PushItemWidth(sliderWidth);
        float sliderFrame = std::clamp(m_currentFrame, m_startFrame, m_endFrame);
        if (ImGui::SliderFloat("##FrameSlider", &sliderFrame, m_startFrame, m_endFrame, "Frame %.1f",
                               ImGuiSliderFlags_AlwaysClamp)) {
            sliderFrame = std::isfinite(sliderFrame) ? std::clamp(sliderFrame, m_startFrame, m_endFrame) : m_startFrame;
            if (m_seekFrameCallback) {
                m_seekFrameCallback(sliderFrame);
            } else if (m_stepFrameCallback) {
                const int delta = static_cast<int>(sliderFrame - m_currentFrame);
                if (delta != 0) {
                    m_stepFrameCallback(delta);
                }
            }
            m_currentFrame = sliderFrame;
        }
        ImGui::PopItemWidth();

        ImGui::SameLine();

        if (ImGui::Button(">>", buttonSize)) {
            if (m_stepFrameCallback) {
                m_stepFrameCallback(1);
            } else {
                m_currentFrame = std::min(m_endFrame, m_currentFrame + 1.0f);
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Next Frame (Right)");
        }

        ImGui::SameLine();

        ImGui::PushItemWidth(speedWidth);
        float speed = std::clamp(m_playbackSpeed, -4.0f, 4.0f);
        if (ImGui::DragFloat("##Speed", &speed, 0.05f, -4.0f, 4.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp)) {
            m_playbackSpeed = std::isfinite(speed) ? std::clamp(speed, -4.0f, 4.0f) : 1.0f;
            if (m_playbackSpeedCallback) {
                m_playbackSpeedCallback(m_playbackSpeed);
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Playback Speed (negative = reverse)");
        }
        ImGui::PopItemWidth();

        ImGui::SameLine();

        bool loop = m_loop;
        if (ImGui::Checkbox("Loop", &loop)) {
            m_loop = loop;
            if (m_loopCallback) {
                m_loopCallback(m_loop);
            }
        }
    }
    ImGui::End();

    if (pushedStyleVars > 0) {
        ImGui::PopStyleVar(pushedStyleVars);
    }
}

void ImGuiUI::renderStats() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    if (!viewport) {
        return;
    }
    const float dpiScale = (ImGui::GetStyle().FontScaleDpi > 0.1f) ? ImGui::GetStyle().FontScaleDpi : 1.0f;
    const bool compactViewport = isCompactViewportSize(viewport->Size.x, viewport->Size.y, dpiScale);
    if (!compactViewport) {
        m_statsExpandedInCompact = false;
    }

    const bool useCompactStats = compactViewport && !m_statsExpandedInCompact;
    // Preserve persisted imgui.ini placement on Frame 1 in full mode; force layout only on real
    // compact<->full or collapsed<->expanded transitions, or Frame-1 compact launch.
    const bool modeTransition = m_statsLayoutInitialized && ((useCompactStats != m_statsLastLayoutCompact) ||
                                                             (compactViewport != m_statsLastViewportCompact));
    const bool forceLayout = modeTransition || (!m_statsLayoutInitialized && useCompactStats);
    m_statsLayoutInitialized = true;
    m_statsLastLayoutCompact = useCompactStats;
    m_statsLastViewportCompact = compactViewport;
    m_statsRenderedCompact = useCompactStats;

    auto clampPosToWorkArea = [&](const ImVec2& pos, const ImVec2& size) -> ImVec2 {
        const float minX = viewport->WorkPos.x;
        const float minY = std::max(viewport->WorkPos.y, ImGui::GetFrameHeight());
        const float maxX = std::max(minX, viewport->WorkPos.x + viewport->WorkSize.x - size.x);
        const float maxY = std::max(minY, viewport->WorkPos.y + viewport->WorkSize.y - size.y);
        return ImVec2(std::clamp(pos.x, minX, maxX), std::clamp(pos.y, minY, maxY));
    };

    auto applyNextStatsPos = [&](const ImVec2& defaultPos, const ImVec2& expectedSize) {
        if (forceLayout) {
            ImGui::SetNextWindowPos(clampPosToWorkArea(defaultPos, expectedSize), ImGuiCond_Always);
            return;
        }
        // Pre-Begin clamp using the tracked previous-frame rect eliminates 1-frame off-screen
        // flash when the viewport shrinks past a previously dragged Stats window.
        if (m_statsHasLastWindowRect) {
            const ImVec2 prevPos(m_statsLastPosX, m_statsLastPosY);
            const ImVec2 clampedPrev = clampPosToWorkArea(prevPos, expectedSize);
            if (std::abs(clampedPrev.x - prevPos.x) > 0.5f || std::abs(clampedPrev.y - prevPos.y) > 0.5f) {
                ImGui::SetNextWindowPos(clampedPrev, ImGuiCond_Always);
                return;
            }
        }
        ImGui::SetNextWindowPos(defaultPos, ImGuiCond_FirstUseEver);
    };

    auto clampCurrentWindowInsideWorkArea = [&]() {
        const ImVec2 winPos = ImGui::GetWindowPos();
        const ImVec2 winSize = ImGui::GetWindowSize();
        const ImVec2 clampedPos = clampPosToWorkArea(winPos, winSize);
        if (std::abs(clampedPos.x - winPos.x) > 0.5f || std::abs(clampedPos.y - winPos.y) > 0.5f) {
            ImGui::SetWindowPos(clampedPos, ImGuiCond_Always);
            m_statsLastPosX = clampedPos.x;
            m_statsLastPosY = clampedPos.y;
        } else {
            m_statsLastPosX = winPos.x;
            m_statsLastPosY = winPos.y;
        }
        m_statsLastSizeX = winSize.x;
        m_statsLastSizeY = winSize.y;
        m_statsHasLastWindowRect = true;
    };

    if (useCompactStats) {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(7.0f * dpiScale, 5.0f * dpiScale));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f * dpiScale, 3.0f * dpiScale));

        const float menuBarBottom = std::max(viewport->WorkPos.y, ImGui::GetFrameHeight());
        const ImVec2 compactExpectedSize =
            forceLayout ? ImVec2(0.0f, 0.0f) : ImVec2(m_statsLastSizeX, m_statsLastSizeY);
        applyNextStatsPos(ImVec2(viewport->WorkPos.x + 8.0f, menuBarBottom + 6.0f), compactExpectedSize);
        ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImVec2(viewport->WorkSize.x, viewport->WorkSize.y));
        ImGui::SetNextWindowBgAlpha(0.72f);

        const ImGuiWindowFlags compactFlags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize |
                                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoCollapse;

        if (ImGui::Begin("Stats", &m_showStats, compactFlags)) {
            clampCurrentWindowInsideWorkArea();
            ImGui::Text("%.1f FPS | %.1f ms", ImGui::GetIO().Framerate, m_telemetry.totalGpuMs);
            if (m_telemetry.renderWidth > 0u && m_telemetry.renderHeight > 0u) {
                ImGui::SameLine();
                ImGui::TextDisabled("%ux%u", m_telemetry.renderWidth, m_telemetry.renderHeight);
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("+##ExpandStats")) {
                m_statsExpandedInCompact = true;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Expand full Stats");
            }

            ImGui::Text("Anim: %.1f/%.0f (%s)", m_currentFrame, m_endFrame, m_playing ? "Play" : "Pause");
            if (m_giSettings.debugView != DebugView::Final) {
                ImGui::SameLine();
                ImGui::TextDisabled("| %s", debugViewName(m_giSettings.debugView));
            } else if (!m_selection.empty()) {
                ImGui::SameLine();
                ImGui::TextDisabled("| Sel: %zu", m_selection.size());
            }
        }
        ImGui::End();
        ImGui::PopStyleVar(2);
        return;
    }

    if (compactViewport) {
        const float menuBarBottom = std::max(viewport->WorkPos.y, ImGui::GetFrameHeight());
        const float maxAvailW = std::max(1.0f, viewport->WorkSize.x - 16.0f);
        const float maxAvailH =
            std::max(1.0f, viewport->WorkSize.y - std::min(68.0f * dpiScale, viewport->WorkSize.y * 0.35f));
        const float expandedW = std::clamp(320.0f * dpiScale, std::min(180.0f, maxAvailW), maxAvailW);
        const float expandedH = std::clamp(280.0f * dpiScale, std::min(100.0f, maxAvailH), maxAvailH);
        applyNextStatsPos(ImVec2(viewport->WorkPos.x + 8.0f, menuBarBottom + 6.0f), ImVec2(expandedW, expandedH));
        ImGui::SetNextWindowSize(ImVec2(expandedW, expandedH), ImGuiCond_Always);
    } else {
        const float fullW = std::min(320.0f * dpiScale, std::max(1.0f, viewport->WorkSize.x - 16.0f));
        const float fullH = std::min(280.0f * dpiScale, std::max(1.0f, viewport->WorkSize.y - 40.0f));
        applyNextStatsPos(ImVec2(viewport->WorkPos.x + 10.0f, viewport->WorkPos.y + 32.0f), ImVec2(fullW, fullH));
        // Stats is NoResize, so always enforce fullW x fullH in full mode; a stale compact Size
        // saved in imgui.ini must never permanently clip the full Stats panel while Pos is preserved.
        ImGui::SetNextWindowSize(ImVec2(fullW, fullH), ImGuiCond_Always);
    }
    ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImVec2(viewport->WorkSize.x, viewport->WorkSize.y));

    ImGuiWindowFlags windowFlags = ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse;
    if (!compactViewport) {
        windowFlags |= ImGuiWindowFlags_NoScrollbar;
    }

    if (ImGui::Begin("Stats", &m_showStats, windowFlags)) {
        clampCurrentWindowInsideWorkArea();
        if (compactViewport) {
            if (ImGui::SmallButton("-##CollapseStats")) {
                m_statsExpandedInCompact = false;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Compact Stats HUD");
            }
            ImGui::SameLine();
        }
        if (!m_gpuDeviceName.empty()) {
            ImGui::Text("GPU: %s", m_gpuDeviceName.c_str());
        } else {
            ImGui::Text("USD Vulkan Engine (OpenPBR + Lumen GI)");
        }
        ImGui::Separator();
        ImGui::Text("FPS: %.1f | GPU: %.2f ms (GI #%u)", ImGui::GetIO().Framerate, m_telemetry.totalGpuMs,
                    m_giStats.frameIndex);
        ImGui::Text("Anim: %.1f / %.1f (%s)", m_currentFrame, m_endFrame, m_playing ? "Playing" : "Paused");
        if (m_giSettings.renderMode == RenderMode::PathTracer) {
            ImGui::Text("Mode: Path Tracer (%u/%u%s)", m_giStats.ptAccumulatedSamples,
                        m_giStats.ptMaxAccumulatedSamples, m_giStats.ptConvergedIdle ? " IDLE" : "");
        } else {
            ImGui::Text("Mode: %s", renderModeName(m_giSettings.renderMode));
        }
        ImGui::Text("Tonemap: %s (Exp %.2f)", tonemapModeName(m_giSettings.tonemapMode), m_giSettings.exposure);
        if (m_giSettings.debugView != DebugView::Final) {
            ImGui::Text("Debug: %s", debugViewName(m_giSettings.debugView));
        }

        const char* rtLabel =
            !m_rayTracingSupported ? "Unavailable" : (m_giStats.rtActive ? "Active (RTX)" : "Fallback (Disabled)");
        ImGui::Text("Hardware RT: %s", rtLabel);
        ImGui::Separator();
        ImGui::Text("Scene: %u protos, %u insts, %u lights", m_giStats.prototypeCount, m_giStats.instanceCount,
                    m_giStats.lightCount);
        ImGui::Text("Materials: %u (%u MtlX) | Cull: %u/%u", m_giStats.materialCount, m_giStats.proceduralMaterialCount,
                    m_telemetry.cullStats.visibleInstances, m_telemetry.cullStats.totalInstances);
        const double vramMiB = static_cast<double>(m_telemetry.textureResidency.vramUsageBytes) / (1024.0 * 1024.0);
        ImGui::Text("BLAS: %u | VRAM: %.1f MiB (%u tex)", m_giStats.blasCount, vramMiB,
                    m_telemetry.textureResidency.residentTextureCount);

        if (m_selection.empty()) {
            ImGui::TextDisabled("Selection: None");
        } else {
            const SelectionItem* primary = m_selection.primary();
            std::string label = primary ? truncateLeftPath(primary->primPath, 24u) : std::string{};
            if (primary && primary->isPointInstance()) {
                label += " [#" + std::to_string(primary->pointInstanceIndex) + "]";
            }
            ImGui::Text("Selection: %zu (%s)", m_selection.size(), label.c_str());
        }

        if (!m_shortCurrentFile.empty()) {
            ImGui::Separator();
            ImGui::Text("Asset: %s", m_shortCurrentFile.c_str());
        }
    }
    ImGui::End();
}

} // namespace usd_vk
