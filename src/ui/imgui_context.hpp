#pragma once

#include <GLFW/glfw3.h>

#include <cstdint>
#include <string>
#include <string_view>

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

    // Non-copyable, non-movable
    ImGuiContext(const ImGuiContext&) = delete;
    ImGuiContext& operator=(const ImGuiContext&) = delete;
    ImGuiContext(ImGuiContext&&) = delete;
    ImGuiContext& operator=(ImGuiContext&&) = delete;

    [[nodiscard]] bool initialize(GLFWwindow* window,
                                  bool enableIniPersistence = true,
                                  bool srgbSwapchain = false);
    void shutdown();

    [[nodiscard]] bool isInitialized() const noexcept { return m_initialized; }
    [[nodiscard]] void* getRawContext() const noexcept { return m_context; }
    [[nodiscard]] ImGuiIO* getIO() const noexcept { return m_io; }
    [[nodiscard]] ImGuiStyle* getStyle() const noexcept { return m_style; }
    [[nodiscard]] float getContentScale() const noexcept { return m_contentScale; }
    [[nodiscard]] const std::string& getIniFilename() const noexcept { return m_iniFilename; }

    void setLinearizeStyleForSrgb(bool enabled);
    [[nodiscard]] bool isLinearizeStyleForSrgb() const noexcept { return m_linearizeForSrgb; }

    void setDarkTheme();
    void setLightTheme();

    /**
     * @brief Override ImGui mouse position deterministically during automated GUI tests.
     */
    void setSimulatedMousePos(float x, float y);
    void clearSimulatedMousePos();

    /**
     * @brief Lock out stray OS cursor events while running automated GUI tests.
     */
    void setInputLockedForTesting(bool locked) noexcept { m_inputLockedForTesting = locked; }
    [[nodiscard]] bool isInputLockedForTesting() const noexcept { return m_inputLockedForTesting; }

    /**
     * @brief Inject text/character input directly into Dear ImGui IO.
     */
    void simulateChar(uint32_t codepoint);
    void simulateTextInput(std::string_view utf8);

    /**
     * @brief Start a new GLFW + ImGui frame.
     * Call after ImGuiRenderer::newFrame() and before building UI widgets.
     * @param fixedDeltaTime Optional fixed timestep in seconds (>0 overrides wall-clock io.DeltaTime
     *                       for deterministic double-click/hover/repeat timing in automated tests).
     */
    void newFrame(float fixedDeltaTime = 0.0f);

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
    bool m_inputLockedForTesting = false;
    float m_simulatedMouseX = 0.0f;
    float m_simulatedMouseY = 0.0f;
    std::string m_iniFilename;
};

} // namespace usd_vk
