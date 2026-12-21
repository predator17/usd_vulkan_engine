#pragma once

#include <GLFW/glfw3.h>

// Forward declarations for Dear ImGui
struct ImGuiIO;
struct ImGuiStyle;

namespace usd_vk {

/**
 * @brief Manages Dear ImGui context and GLFW platform backend lifecycle.
 */
class ImGuiContext {
public:
    ImGuiContext();
    ~ImGuiContext();

    // Non-copyable
    ImGuiContext(const ImGuiContext&) = delete;
    ImGuiContext& operator=(const ImGuiContext&) = delete;

    bool initialize(GLFWwindow* window, bool enableIniPersistence = true);
    void shutdown();

    bool isInitialized() const { return m_initialized; }
    ImGuiIO* getIO() const { return m_io; }
    ImGuiStyle* getStyle() const { return m_style; }

    void setDarkTheme();
    void setLightTheme();

    /**
     * @brief Override ImGui mouse position deterministically during automated GUI tests.
     */
    void setSimulatedMousePos(float x, float y);
    void clearSimulatedMousePos();

    /**
     * @brief Start a new GLFW + ImGui frame.
     * Call after ImGuiRenderer::newFrame() and before building UI widgets.
     */
    void newFrame();

    /**
     * @brief Finalize ImGui draw data for the current frame (calls ImGui::Render()).
     */
    void render();

private:
    bool m_initialized = false;
    ImGuiIO* m_io = nullptr;
    ImGuiStyle* m_style = nullptr;
    bool m_hasSimulatedMousePos = false;
    float m_simulatedMouseX = 0.0f;
    float m_simulatedMouseY = 0.0f;
};

} // namespace usd_vk
