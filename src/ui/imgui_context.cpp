#include "imgui_context.hpp"

#include "imgui.h"
#include "imgui_impl_glfw.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>

namespace usd_vk {

namespace {

std::string resolveUserConfigIniPath() {
    namespace fs = std::filesystem;
    fs::path configBase;

#if defined(_WIN32)
    if (const char* appData = std::getenv("APPDATA"); appData && appData[0] != '\0') {
        configBase = fs::path(appData);
    } else if (const char* localAppData = std::getenv("LOCALAPPDATA");
               localAppData && localAppData[0] != '\0') {
        configBase = fs::path(localAppData);
    }
#elif defined(__APPLE__)
    if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
        configBase = fs::path(home) / "Library" / "Application Support";
    }
#else
    if (const char* xdgConfig = std::getenv("XDG_CONFIG_HOME");
        xdgConfig && xdgConfig[0] != '\0') {
        configBase = fs::path(xdgConfig);
    } else if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
        configBase = fs::path(home) / ".config";
    }
#endif

    if (configBase.empty()) {
        return {};
    }

    const fs::path appConfigDir = configBase / "usd_vulkan_engine";
    std::error_code ec;
    fs::create_directories(appConfigDir, ec);
    if (ec && !fs::is_directory(appConfigDir, ec)) {
        SPDLOG_WARN("ImGuiContext: Unable to create config directory '{}': {}",
                    appConfigDir.string(), ec.message());
        return {};
    }

    return (appConfigDir / "imgui.ini").string();
}

float srgbToLinearChannel(float c) {
    c = std::clamp(c, 0.0f, 1.0f);
    if (c <= 0.04045f) {
        return c / 12.92f;
    }
    return std::pow((c + 0.055f) / 1.055f, 2.4f);
}

void linearizeStyleColors(ImGuiStyle& style) {
    for (ImVec4& col : style.Colors) {
        col.x = srgbToLinearChannel(col.x);
        col.y = srgbToLinearChannel(col.y);
        col.z = srgbToLinearChannel(col.z);
    }
}

} // namespace

ImGuiContext::ImGuiContext() = default;

ImGuiContext::~ImGuiContext() {
    shutdown();
}

bool ImGuiContext::initialize(GLFWwindow* window,
                              bool enableIniPersistence,
                              bool srgbSwapchain) {
    if (m_initialized) {
        SPDLOG_WARN("ImGuiContext already initialized");
        return true;
    }

    if (!window) {
        SPDLOG_ERROR("ImGuiContext::initialize called with null GLFWwindow");
        return false;
    }

    IMGUI_CHECKVERSION();
    ::ImGuiContext* ctx = ImGui::CreateContext();
    if (!ctx) {
        SPDLOG_ERROR("Failed to create Dear ImGui context");
        return false;
    }
    m_context = ctx;
    ImGui::SetCurrentContext(ctx);

    m_io = &ImGui::GetIO();
    m_style = &ImGui::GetStyle();
    m_linearizeForSrgb = srgbSwapchain;
    m_isDarkTheme = true;

    m_io->LogFilename = nullptr;
    if (enableIniPersistence) {
        m_iniFilename = resolveUserConfigIniPath();
        m_io->IniFilename = m_iniFilename.empty() ? nullptr : m_iniFilename.c_str();
    } else {
        m_iniFilename.clear();
        m_io->IniFilename = nullptr;
    }

    m_io->ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    m_io->ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;

    setDarkTheme();

    if (!ImGui_ImplGlfw_InitForVulkan(window, true)) {
        SPDLOG_ERROR("Failed to initialize ImGui GLFW backend");
        ImGui::SetCurrentContext(static_cast<::ImGuiContext*>(m_context));
        ImGui::DestroyContext(static_cast<::ImGuiContext*>(m_context));
        m_context = nullptr;
        m_io = nullptr;
        m_style = nullptr;
        return false;
    }

    // Apply GLFW per-window HiDPI content scaling cleanly and let Dear ImGui v1.93.1
    // select its embedded vector/bitmap font automatically for crisp scaling.
    float mainScale = ImGui_ImplGlfw_GetContentScaleForWindow(window);
    if (!std::isfinite(mainScale) || mainScale <= 0.1f) {
        mainScale = 1.0f;
    }
    m_contentScale = std::clamp(mainScale, 0.5f, 4.0f);
    m_style->ScaleAllSizes(m_contentScale);
    m_style->FontScaleDpi = m_contentScale;

    m_initialized = true;
    SPDLOG_INFO("ImGuiContext initialized (scale={:.2f}x, srgbLinearized={})",
                m_contentScale, m_linearizeForSrgb ? "yes" : "no");
    return true;
}

void ImGuiContext::shutdown() {
    if (!m_initialized) {
        return;
    }

    if (m_context) {
        auto* ctx = static_cast<::ImGuiContext*>(m_context);
        ImGui::SetCurrentContext(ctx);
        ImGui_ImplGlfw_Shutdown();
        ImGui::DestroyContext(ctx);
        m_context = nullptr;
    }

    m_io = nullptr;
    m_style = nullptr;
    m_contentScale = 1.0f;
    m_hasSimulatedMousePos = false;
    m_iniFilename.clear();
    m_initialized = false;

    SPDLOG_INFO("ImGuiContext shutdown");
}

void ImGuiContext::setLinearizeStyleForSrgb(bool enabled) {
    if (m_linearizeForSrgb == enabled) {
        return;
    }
    m_linearizeForSrgb = enabled;
    if (m_isDarkTheme) {
        setDarkTheme();
    } else {
        setLightTheme();
    }
}

void ImGuiContext::setDarkTheme() {
    m_isDarkTheme = true;
    if (!m_context || !m_style) {
        return;
    }
    ImGui::SetCurrentContext(static_cast<::ImGuiContext*>(m_context));
    ImGui::StyleColorsDark(m_style);
    if (m_linearizeForSrgb) {
        linearizeStyleColors(*m_style);
    }
}

void ImGuiContext::setLightTheme() {
    m_isDarkTheme = false;
    if (!m_context || !m_style) {
        return;
    }
    ImGui::SetCurrentContext(static_cast<::ImGuiContext*>(m_context));
    ImGui::StyleColorsLight(m_style);
    if (m_linearizeForSrgb) {
        linearizeStyleColors(*m_style);
    }
}

void ImGuiContext::setSimulatedMousePos(float x, float y) {
    m_hasSimulatedMousePos = true;
    m_simulatedMouseX = x;
    m_simulatedMouseY = y;
    if (m_initialized && m_context && m_io) {
        ImGui::SetCurrentContext(static_cast<::ImGuiContext*>(m_context));
        m_io->AddMousePosEvent(x, y);
    }
}

void ImGuiContext::clearSimulatedMousePos() {
    m_hasSimulatedMousePos = false;
}

void ImGuiContext::simulateChar(uint32_t codepoint) {
    if (!m_initialized || !m_context || !m_io || codepoint == 0u) {
        return;
    }
    ImGui::SetCurrentContext(static_cast<::ImGuiContext*>(m_context));
    m_io->AddInputCharacter(codepoint);
}

void ImGuiContext::simulateTextInput(std::string_view utf8) {
    if (!m_initialized || !m_context || !m_io || utf8.empty()) {
        return;
    }
    ImGui::SetCurrentContext(static_cast<::ImGuiContext*>(m_context));
    const std::string nullTerminated(utf8);
    m_io->AddInputCharactersUTF8(nullTerminated.c_str());
}

void ImGuiContext::newFrame(float fixedDeltaTime) {
    if (!m_initialized || !m_context) {
        SPDLOG_ERROR("ImGuiContext::newFrame called before initialization");
        return;
    }

    ImGui::SetCurrentContext(static_cast<::ImGuiContext*>(m_context));
    ImGui_ImplGlfw_NewFrame();
    if (fixedDeltaTime > 0.0f && m_io) {
        m_io->DeltaTime = std::clamp(fixedDeltaTime, 1e-4f, 0.25f);
    }
    if (m_hasSimulatedMousePos && m_io) {
        m_io->AddMousePosEvent(m_simulatedMouseX, m_simulatedMouseY);
    }
    ImGui::NewFrame();
}

void ImGuiContext::render() {
    if (!m_initialized || !m_context) {
        return;
    }

    ImGui::SetCurrentContext(static_cast<::ImGuiContext*>(m_context));
    ImGui::Render();
}

} // namespace usd_vk
