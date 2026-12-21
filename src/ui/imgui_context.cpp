#include "imgui_context.hpp"

#include "imgui.h"
#include "imgui_impl_glfw.h"

#include <spdlog/spdlog.h>

namespace usd_vk {

ImGuiContext::ImGuiContext() = default;

ImGuiContext::~ImGuiContext() {
    shutdown();
}

bool ImGuiContext::initialize(GLFWwindow* window, bool enableIniPersistence) {
    if (m_initialized) {
        SPDLOG_WARN("ImGuiContext already initialized");
        return true;
    }

    if (!window) {
        SPDLOG_ERROR("ImGuiContext::initialize called with null GLFWwindow");
        return false;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();

    m_io = &ImGui::GetIO();
    m_style = &ImGui::GetStyle();

    if (!enableIniPersistence) {
        m_io->IniFilename = nullptr;
        m_io->LogFilename = nullptr;
    }

    m_io->ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    m_io->ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;

    setDarkTheme();

    if (!ImGui_ImplGlfw_InitForVulkan(window, true)) {
        SPDLOG_ERROR("Failed to initialize ImGui GLFW backend");
        ImGui::DestroyContext();
        m_io = nullptr;
        m_style = nullptr;
        return false;
    }

    m_io->Fonts->AddFontDefault();

    m_initialized = true;
    SPDLOG_INFO("ImGuiContext initialized");
    return true;
}

void ImGuiContext::shutdown() {
    if (!m_initialized) {
        return;
    }

    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();

    m_io = nullptr;
    m_style = nullptr;
    m_hasSimulatedMousePos = false;
    m_initialized = false;

    SPDLOG_INFO("ImGuiContext shutdown");
}

void ImGuiContext::setDarkTheme() {
    if (!m_style) {
        return;
    }
    ImGui::StyleColorsDark();
}

void ImGuiContext::setLightTheme() {
    if (!m_style) {
        return;
    }
    ImGui::StyleColorsLight();
}

void ImGuiContext::setSimulatedMousePos(float x, float y) {
    m_hasSimulatedMousePos = true;
    m_simulatedMouseX = x;
    m_simulatedMouseY = y;
    if (m_initialized && m_io) {
        m_io->AddMousePosEvent(x, y);
    }
}

void ImGuiContext::clearSimulatedMousePos() {
    m_hasSimulatedMousePos = false;
}

void ImGuiContext::newFrame() {
    if (!m_initialized) {
        SPDLOG_ERROR("ImGuiContext::newFrame called before initialization");
        return;
    }

    ImGui_ImplGlfw_NewFrame();
    if (m_hasSimulatedMousePos && m_io) {
        m_io->AddMousePosEvent(m_simulatedMouseX, m_simulatedMouseY);
    }
    ImGui::NewFrame();
}

void ImGuiContext::render() {
    if (!m_initialized) {
        return;
    }

    ImGui::Render();
}

} // namespace usd_vk
