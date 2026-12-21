#include "imgui_ui.hpp"

#include "ImGuiFileDialog.h"
#include "imgui.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace usd_vk {

namespace {

const char* renderModeName(RenderMode mode) {
    switch (mode) {
        case RenderMode::Solid:     return "Solid";
        case RenderMode::Wireframe: return "Wireframe";
        case RenderMode::OpenPBR:   return "OpenPBR (Direct + Env)";
        case RenderMode::LumenGI:   return "Lumen GI (Hybrid RT)";
    }
    return "Lumen GI (Hybrid RT)";
}

const char* debugViewName(DebugView view) {
    switch (view) {
        case DebugView::Final:             return "Final";
        case DebugView::Albedo:            return "Albedo";
        case DebugView::Normals:           return "Normals";
        case DebugView::RoughnessMetallic: return "Roughness / Metallic";
        case DebugView::DirectLighting:    return "Direct Lighting";
        case DebugView::IndirectGI:        return "Indirect GI";
        case DebugView::Reflections:       return "Reflections";
        case DebugView::SurfaceCache:      return "Surface Cache";
        case DebugView::MotionVectors:     return "Motion Vectors";
    }
    return "Final";
}

const char* tonemapModeName(TonemapMode mode) {
    switch (mode) {
        case TonemapMode::ACES: return "ACES Filmic";
        case TonemapMode::AgX:  return "AgX";
        case TonemapMode::None: return "None (Linear)";
    }
    return "ACES Filmic";
}

constexpr const char* kUsdFileDialogKey = "ChooseUSDFile";
constexpr const char* kUsdFileFilter =
    "USD & MaterialX{.usda,.usdc,.usd,.usdz,.mtlx},.usda,.usdc,.usd,.usdz,.mtlx";

} // namespace

ImGuiUI::ImGuiUI() {
    m_filePathBuffer[0] = '\0';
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

void ImGuiUI::setCurrentFile(const std::string& file) {
    m_currentFile = file;
    copyPathToBuffer(file);

    if (!file.empty()) {
        auto it = std::find(m_recentFiles.begin(), m_recentFiles.end(), file);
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
    renderMainMenuBar();
    renderPlaybackControls();
    if (m_showGIControls) {
        renderGIControls();
    }
    if (m_showStats) {
        renderStats();
    }
    if (m_showFileLoader) {
        renderFileLoader();
    }
}

void ImGuiUI::renderMainMenuBar() {
    if (!ImGui::BeginMainMenuBar()) {
        return;
    }

    if (ImGui::BeginMenu("File")) {
        if (ImGui::MenuItem("Open USD / MaterialX...", "Ctrl+O")) {
            m_showFileLoader = true;
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Exit", "Alt+F4")) {
            if (m_exitCallback) {
                m_exitCallback();
            }
        }
        ImGui::EndMenu();
    }

    if (ImGui::BeginMenu("View")) {
        ImGui::Checkbox("Show Stats", &m_showStats);
        ImGui::Checkbox("Lumen GI Controls", &m_showGIControls);
        if (ImGui::MenuItem("Reset / Frame Camera", "Home")) {
            if (m_resetCameraCallback) {
                m_resetCameraCallback();
            }
        }
        ImGui::Separator();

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
                RenderMode::LumenGI,
                RenderMode::OpenPBR,
                RenderMode::Solid,
                RenderMode::Wireframe,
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
                DebugView::Final,
                DebugView::Albedo,
                DebugView::Normals,
                DebugView::RoughnessMetallic,
                DebugView::DirectLighting,
                DebugView::IndirectGI,
                DebugView::Reflections,
                DebugView::SurfaceCache,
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
            for (int i = 0; i < static_cast<int>(m_cameraNames.size()); ++i) {
                const bool selected = (m_activeCameraIndex == i);
                if (ImGui::MenuItem(m_cameraNames[static_cast<size_t>(i)].c_str(), nullptr, selected)) {
                    m_activeCameraIndex = i;
                    if (m_cameraSelectCallback) {
                        m_cameraSelectCallback(i);
                    }
                }
            }
            ImGui::EndMenu();
        }

        if (!m_variantSets.empty() && ImGui::BeginMenu("USD Variants")) {
            for (auto& vs : m_variantSets) {
                const std::string label = vs.primPath + " : " + vs.variantSetName;
                if (ImGui::BeginMenu(label.c_str())) {
                    for (const auto& variant : vs.variants) {
                        const bool selected = (vs.currentSelection == variant);
                        if (ImGui::MenuItem(variant.c_str(), nullptr, selected)) {
                            vs.currentSelection = variant;
                            if (m_variantSelectCallback) {
                                m_variantSelectCallback(vs.primPath, vs.variantSetName, variant);
                            }
                        }
                    }
                    ImGui::EndMenu();
                }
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
}

void ImGuiUI::renderGIControls() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - 320.0f, viewport->WorkPos.y + 32.0f),
        ImGuiCond_FirstUseEver
    );
    ImGui::SetNextWindowSize(ImVec2(310.0f, 320.0f), ImGuiCond_FirstUseEver);

    if (ImGui::Begin("Lumen GI Controls", &m_showGIControls)) {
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

        if (ImGui::SliderFloat("Exposure", &m_giSettings.exposure, 0.1f, 4.0f, "%.2f")) {
            changed = true;
        }
        if (ImGui::SliderFloat("GI Intensity", &m_giSettings.giIntensity, 0.0f, 3.0f, "%.2f")) {
            changed = true;
        }

        int bounces = static_cast<int>(m_giSettings.giBounceCount);
        if (ImGui::SliderInt("GI Bounces", &bounces, 0, 4)) {
            m_giSettings.giBounceCount = static_cast<uint32_t>(bounces);
            changed = true;
        }

        int rpp = static_cast<int>(m_giSettings.raysPerPixel);
        if (ImGui::SliderInt("Rays / Pixel", &rpp, 1, 4)) {
            m_giSettings.raysPerPixel = static_cast<uint32_t>(rpp);
            changed = true;
        }

        if (ImGui::SliderFloat("Temporal Alpha", &m_giSettings.temporalBlendAlpha, 0.02f, 0.50f, "%.2f")) {
            changed = true;
        }

        if (changed && m_giSettingsCallback) {
            m_giSettingsCallback(m_giSettings);
        }
    }
    ImGui::End();
}

void ImGuiUI::renderFileLoader() {
    if (!m_showFileLoader) {
        return;
    }

    ImGui::SetNextWindowSize(ImVec2(600.0f, 400.0f), ImGuiCond_FirstUseEver);
    const ImGuiWindowFlags windowFlags = ImGuiWindowFlags_NoScrollbar |
                                         ImGuiWindowFlags_NoScrollWithMouse;

    if (ImGui::Begin("Open USD / MaterialX File", &m_showFileLoader, windowFlags)) {
        ImGui::Text("Select a USD or MaterialX file to load:");
        ImGui::Spacing();

        ImGui::Text("File Path:");
        ImGui::SameLine();
        if (ImGui::Button("Browse...")) {
            IGFD::FileDialogConfig config;
            config.path = ".";
            IGFD::FileDialog::Instance()->OpenDialog(
                kUsdFileDialogKey,
                "Choose USD / MaterialX File",
                kUsdFileFilter,
                config
            );
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputText("##FilePath", m_filePathBuffer,
                         sizeof(m_filePathBuffer), ImGuiInputTextFlags_None);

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
            if (!path.empty() && m_loadFileCallback) {
                setCurrentFile(path);
                m_loadFileCallback(path);
                m_showFileLoader = false;
                SPDLOG_INFO("Requested load of asset: {}", path);
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(80.0f, 0.0f))) {
            m_showFileLoader = false;
        }
    }
    ImGui::End();

    if (IGFD::FileDialog::Instance()->Display(kUsdFileDialogKey,
                                              ImGuiWindowFlags_NoCollapse,
                                              ImVec2(640.0f, 420.0f))) {
        if (IGFD::FileDialog::Instance()->IsOk()) {
            const std::string selectedPath = IGFD::FileDialog::Instance()->GetFilePathName();
            copyPathToBuffer(selectedPath);
        }
        IGFD::FileDialog::Instance()->Close();
    }
}

void ImGuiUI::renderPlaybackControls() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
               viewport->WorkPos.y + viewport->WorkSize.y - 16.0f),
        ImGuiCond_Always,
        ImVec2(0.5f, 1.0f)
    );
    const float barWidth = std::min(560.0f, std::max(260.0f, viewport->WorkSize.x - 16.0f));
    ImGui::SetNextWindowSize(ImVec2(barWidth, 48.0f), ImGuiCond_Always);

    const ImGuiWindowFlags windowFlags = ImGuiWindowFlags_NoTitleBar |
                                         ImGuiWindowFlags_NoResize |
                                         ImGuiWindowFlags_NoMove |
                                         ImGuiWindowFlags_NoScrollbar |
                                         ImGuiWindowFlags_NoScrollWithMouse |
                                         ImGuiWindowFlags_NoCollapse |
                                         ImGuiWindowFlags_NoBackground;

    if (ImGui::Begin("PlaybackControls", nullptr, windowFlags)) {
        const ImVec2 buttonSize(38.0f, 28.0f);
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

        ImGui::PushItemWidth(220.0f);
        float sliderFrame = m_currentFrame;
        if (ImGui::SliderFloat("##FrameSlider", &sliderFrame, m_startFrame, m_endFrame, "Frame %.1f")) {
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

        ImGui::PushItemWidth(70.0f);
        float speed = m_playbackSpeed;
        if (ImGui::DragFloat("##Speed", &speed, 0.05f, 0.0f, 4.0f, "%.2fx")) {
            m_playbackSpeed = std::clamp(speed, 0.0f, 4.0f);
            if (m_playbackSpeedCallback) {
                m_playbackSpeedCallback(m_playbackSpeed);
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Playback Speed");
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
}

void ImGuiUI::renderStats() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + 10.0f, viewport->WorkPos.y + 32.0f),
        ImGuiCond_FirstUseEver
    );
    ImGui::SetNextWindowSize(ImVec2(305.0f, 255.0f), ImGuiCond_FirstUseEver);

    const ImGuiWindowFlags windowFlags = ImGuiWindowFlags_NoResize |
                                         ImGuiWindowFlags_NoScrollbar |
                                         ImGuiWindowFlags_NoCollapse;

    if (ImGui::Begin("Stats", &m_showStats, windowFlags)) {
        ImGui::Text("USD Vulkan Engine (OpenPBR + Lumen GI)");
        ImGui::Separator();
        ImGui::Text("FPS: %.1f (GI Frame %u)", ImGui::GetIO().Framerate, m_giStats.frameIndex);
        ImGui::Text("Anim: %.1f / %.1f (%s)",
                    m_currentFrame, m_endFrame,
                    m_playing ? "Playing" : "Paused");
        ImGui::Text("Mode: %s", renderModeName(m_giSettings.renderMode));
        ImGui::Text("Tonemap: %s (Exp %.2f)",
                    tonemapModeName(m_giSettings.tonemapMode), m_giSettings.exposure);
        if (m_giSettings.debugView != DebugView::Final) {
            ImGui::Text("Debug: %s", debugViewName(m_giSettings.debugView));
        }

        const char* rtLabel = !m_rayTracingSupported ? "Unavailable"
                                                     : (m_giStats.rtActive ? "Active (RTX)" : "Fallback (Disabled)");
        ImGui::Text("Hardware RT: %s", rtLabel);
        ImGui::Separator();
        ImGui::Text("Scene: %u protos, %u insts, %u lights",
                    m_giStats.prototypeCount, m_giStats.instanceCount, m_giStats.lightCount);
        ImGui::Text("Materials: %u (%u procedural MtlX)",
                    m_giStats.materialCount, m_giStats.proceduralMaterialCount);
        ImGui::Text("BLAS: %u | Cache Cell: %.3fm",
                    m_giStats.blasCount, m_giStats.surfaceCacheCellSize);

        if (!m_currentFile.empty()) {
            ImGui::Separator();
            std::string shortFile = m_currentFile;
            if (shortFile.length() > 34) {
                shortFile = "..." + shortFile.substr(shortFile.length() - 31);
            }
            ImGui::Text("Asset: %s", shortFile.c_str());
        }
    }
    ImGui::End();
}

} // namespace usd_vk
