#pragma once

#include <GLFW/glfw3.h>

// Forward declarations for Dear ImGui (avoid forward-declaring global `struct ImGuiContext`
// here so callers doing `using usd_vk::ImGuiContext;` never hit a namespace collision)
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

    bool initialize(GLFWwindow* window,
                    bool enableIniPersistence = true,
                    bool srgbSwapchain = false);
    void shutdown();

    bool isInitialized() const { return m_initialized; }
    void* getRawContext() const { return m_context; }
    ImGuiIO* getIO() const { return m_io; }
    ImGuiStyle* getStyle() const { return m_style; }
    float getContentScale() const { return m_contentScale; }

    void setLinearizeStyleForSrgb(bool enabled);
    bool isLinearizeStyleForSrgb() const { return m_linearizeForSrgb; }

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
    void* m_context = nullptr;
    ImGuiIO* m_io = nullptr;
    ImGuiStyle* m_style = nullptr;
    float m_contentScale = 1.0f;
    bool m_isDarkTheme = true;
    bool m_linearizeForSrgb = false;
    bool m_hasSimulatedMousePos = false;
    float m_simulatedMouseX = 0.0f;
    float m_simulatedMouseY = 0.0f;
};

} // namespace usd_vk
