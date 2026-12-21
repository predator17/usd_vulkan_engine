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
        case RenderMode::Solid: return "Solid";
        case RenderMode::Wireframe: return "Wireframe";
        case RenderMode::OpenPBR: return "OpenPBR (MaterialX)";
        case RenderMode::HybridGI: return "Hybrid RT GI";
    }
    return "Solid";
}

const char* debugViewName(DebugView view) {
    switch (view) {
        case DebugView::Final: return "Final";
        case DebugView::Albedo: return "Albedo";
        case DebugView::Normals: return "Normals";
        case DebugView::RoughnessMetallic: return "Roughness / Metallic";
        case DebugView::DirectLighting: return "Direct Lighting";
        case DebugView::IndirectGI: return "Indirect GI";
    }
    return "Final";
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
        m_renderMode = RenderMode::Wireframe;
    } else if (m_renderMode == RenderMode::Wireframe) {
        m_renderMode = RenderMode::Solid;
    }
}

void ImGuiUI::setRenderMode(RenderMode mode) {
    m_renderMode = mode;
    m_wireframeMode = (mode == RenderMode::Wireframe);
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
        if (ImGui::MenuItem("Reset Camera")) {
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
                m_renderModeCallback(m_renderMode);
            }
        }

        if (ImGui::BeginMenu("Render Mode")) {
            const RenderMode modes[] = {
                RenderMode::Solid,
                RenderMode::Wireframe,
                RenderMode::OpenPBR,
                RenderMode::HybridGI,
            };
            for (RenderMode mode : modes) {
                const bool disabled = (mode == RenderMode::HybridGI && !m_rayTracingSupported);
                if (disabled) {
                    ImGui::BeginDisabled();
                }
                const bool selected = (m_renderMode == mode);
                if (ImGui::MenuItem(renderModeName(mode), nullptr, selected)) {
                    const bool prevWireframe = m_wireframeMode;
                    setRenderMode(mode);
                    if (m_wireframeCallback && prevWireframe != m_wireframeMode) {
                        m_wireframeCallback(m_wireframeMode);
                    }
                    if (m_renderModeCallback) {
                        m_renderModeCallback(m_renderMode);
                    }
                }
                if (disabled) {
                    ImGui::EndDisabled();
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
            };
            for (DebugView view : views) {
                const bool selected = (m_debugView == view);
                if (ImGui::MenuItem(debugViewName(view), nullptr, selected)) {
                    m_debugView = view;
                    if (m_debugViewCallback) {
                        m_debugViewCallback(m_debugView);
                    }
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

    // Render ImGuiFileDialog properly: check Display() -> IsOk() -> Close()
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
    ImGui::SetNextWindowSize(ImVec2(560.0f, 48.0f), ImGuiCond_Always);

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
    ImGui::SetNextWindowSize(ImVec2(280.0f, 190.0f), ImGuiCond_FirstUseEver);

    const ImGuiWindowFlags windowFlags = ImGuiWindowFlags_NoResize |
                                         ImGuiWindowFlags_NoScrollbar |
                                         ImGuiWindowFlags_NoCollapse;

    if (ImGui::Begin("Stats", &m_showStats, windowFlags)) {
        ImGui::Text("USD Vulkan Engine");
        ImGui::Separator();
        ImGui::Text("FPS: %.1f", ImGui::GetIO().Framerate);
        ImGui::Text("Frame: %.1f / %.1f", m_currentFrame, m_endFrame);
        ImGui::Text("Status: %s (%.2fx%s)",
                    m_playing ? "Playing" : "Paused",
                    m_playbackSpeed,
                    m_loop ? ", Loop" : "");
        ImGui::Text("Mode: %s", renderModeName(m_renderMode));
        if (m_debugView != DebugView::Final) {
            ImGui::Text("Debug: %s", debugViewName(m_debugView));
        }
        ImGui::Text("Hardware RT: %s", m_rayTracingSupported ? "Available" : "Unavailable");

        if (!m_currentFile.empty()) {
            ImGui::Separator();
            std::string shortFile = m_currentFile;
            if (shortFile.length() > 32) {
                shortFile = "..." + shortFile.substr(shortFile.length() - 29);
            }
            ImGui::Text("Asset: %s", shortFile.c_str());
        }
    }
    ImGui::End();
}

} // namespace usd_vk
