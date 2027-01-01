#include "application.hpp"

#include "camera/camera.hpp"
#include "core/path_utils.hpp"
#include "imgui.h"
#include "render/renderer.hpp"
#include "render/vulkan_context.hpp"
#include "render/vulkan_swapchain.hpp"
#include "scene/scene.hpp"
#include "ui/imgui_context.hpp"
#include "ui/imgui_renderer.hpp"
#include "ui/imgui_ui.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#if defined(__linux__) || defined(__APPLE__)
#include <sys/resource.h>
#include <unistd.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <psapi.h>
#endif

namespace usd_vk {

namespace {

double queryPeakRssMB() {
#if defined(__linux__)
    struct rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        return static_cast<double>(ru.ru_maxrss) / 1024.0;
    }
#elif defined(__APPLE__)
    struct rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        return static_cast<double>(ru.ru_maxrss) / (1024.0 * 1024.0);
    }
#elif defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return static_cast<double>(pmc.PeakWorkingSetSize) / (1024.0 * 1024.0);
    }
#endif
    return 0.0;
}

double queryCurrentRssMB() {
#if defined(__linux__)
    std::ifstream statm("/proc/self/statm");
    long totalPages = 0;
    long residentPages = 0;
    if (statm >> totalPages >> residentPages && residentPages > 0) {
        const long pageSize = sysconf(_SC_PAGESIZE);
        if (pageSize > 0) {
            return (static_cast<double>(residentPages) * static_cast<double>(pageSize)) / (1024.0 * 1024.0);
        }
    }
#elif defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }
#endif
    return queryPeakRssMB();
}

double resolvePositiveEnvDouble(const char* name, double minVal, double maxVal) {
    const auto raw = getEnvVar(name);
    if (!raw.has_value()) {
        return 0.0;
    }
    char* end = nullptr;
    const double val = std::strtod(raw->c_str(), &end);
    if (end == raw->c_str() || (end && *end != '\0') || !std::isfinite(val) || val <= 0.0) {
        return 0.0;
    }
    return std::clamp(val, minVal, maxVal);
}

Application* getAppFromWindow(GLFWwindow* window) {
    if (window) {
        if (auto* app = static_cast<Application*>(glfwGetWindowUserPointer(window))) {
            return app;
        }
    }
    return g_application;
}

bool imguiBlocksViewportHotkeys() {
    if (ImGui::GetCurrentContext() == nullptr) {
        return false;
    }
    return ImGui::GetIO().WantTextInput || ImGui::IsAnyItemActive() ||
           ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
}

bool imguiWantsTextInput() {
    return ImGui::GetCurrentContext() != nullptr && ImGui::GetIO().WantTextInput;
}

bool imguiWantsMouse() {
    return ImGui::GetCurrentContext() != nullptr && ImGui::GetIO().WantCaptureMouse;
}

bool imguiBlocksViewportMousePress() {
    if (ImGui::GetCurrentContext() == nullptr) {
        return false;
    }
    return ImGui::GetIO().WantCaptureMouse ||
           ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow | ImGuiHoveredFlags_AllowWhenBlockedByPopup |
                                  ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) ||
           ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
}

class SelectionSetCommand final : public ICommand {
public:
    using ApplyItemsFn = std::function<void(std::span<const SelectionItem>, bool)>;
    using ReadFn = std::function<const SelectionSet&()>;

    SelectionSetCommand(ReadFn readSelection, ApplyItemsFn applySelectionItems, std::vector<SelectionItem> items,
                        std::string opStr, bool revealInOutliner)
        : m_readSelection(std::move(readSelection)), m_applySelectionItems(std::move(applySelectionItems)),
          m_items(std::move(items)), m_opStr(std::move(opStr)), m_revealInOutliner(revealInOutliner) {}

    [[nodiscard]] std::string_view id() const noexcept override { return "selection.set"; }
    [[nodiscard]] std::string label() const override { return m_label; }
    [[nodiscard]] RiskTier riskTier() const noexcept override { return RiskTier::ViewportOnly; }
    [[nodiscard]] bool isUndoable() const noexcept override { return true; }

    [[nodiscard]] CommandResult execute() override {
        const auto parsedOp = selectionOpFromString(m_opStr);
        if (!parsedOp.has_value()) {
            return CommandResult::failure("Invalid selection op: " + m_opStr);
        }

        const SelectionSet& current = m_readSelection();
        m_beforeItems = current.items();

        SelectionSet preview = current;
        const bool changed = preview.apply(*parsedOp, m_items);
        if (!changed) {
            // Re-clicking an already selected prim from the viewport should still expand/reveal it.
            if (m_revealInOutliner && !preview.empty()) {
                m_applySelectionItems(preview.items(), true);
            }
            return CommandResult::noOp("Selection unchanged");
        }

        m_afterItems = preview.items();
        if (m_afterItems.empty()) {
            m_label = "Clear Selection";
        } else if (m_afterItems.size() == 1u) {
            m_label = "Select " + m_afterItems.back().primPath;
        } else {
            m_label = "Select (" + std::to_string(m_afterItems.size()) + " items)";
        }

        m_applySelectionItems(m_afterItems, m_revealInOutliner);
        m_executed = true;
        return CommandResult::success("Selection updated", true);
    }

    [[nodiscard]] CommandResult undo() override {
        if (!m_executed) {
            return CommandResult::failure("selection.set has not been executed");
        }
        m_applySelectionItems(m_beforeItems, !m_beforeItems.empty());
        return CommandResult::success("Selection undone", true);
    }

    [[nodiscard]] CommandResult redo() override {
        if (!m_executed) {
            return execute();
        }
        m_applySelectionItems(m_afterItems, !m_afterItems.empty());
        return CommandResult::success("Selection redone", true);
    }

private:
    ReadFn m_readSelection;
    ApplyItemsFn m_applySelectionItems;
    std::vector<SelectionItem> m_items;
    std::string m_opStr;
    bool m_revealInOutliner = false;
    bool m_executed = false;
    std::string m_label = "Set Selection";
    std::vector<SelectionItem> m_beforeItems;
    std::vector<SelectionItem> m_afterItems;
};

class SelectionClearCommand final : public ICommand {
public:
    using ApplyItemsFn = std::function<void(std::span<const SelectionItem>, bool)>;
    using ReadFn = std::function<const SelectionSet&()>;

    SelectionClearCommand(ReadFn readSelection, ApplyItemsFn applySelectionItems)
        : m_readSelection(std::move(readSelection)), m_applySelectionItems(std::move(applySelectionItems)) {}

    [[nodiscard]] std::string_view id() const noexcept override { return "selection.clear"; }
    [[nodiscard]] std::string label() const override { return "Clear Selection"; }
    [[nodiscard]] RiskTier riskTier() const noexcept override { return RiskTier::ViewportOnly; }
    [[nodiscard]] bool isUndoable() const noexcept override { return true; }

    [[nodiscard]] CommandResult execute() override {
        const SelectionSet& current = m_readSelection();
        if (current.empty()) {
            return CommandResult::noOp("Selection already empty");
        }
        m_beforeItems = current.items();
        m_applySelectionItems({}, false);
        m_executed = true;
        return CommandResult::success("Selection cleared", true);
    }

    [[nodiscard]] CommandResult undo() override {
        if (!m_executed) {
            return CommandResult::failure("selection.clear has not been executed");
        }
        m_applySelectionItems(m_beforeItems, !m_beforeItems.empty());
        return CommandResult::success("Selection restored", true);
    }

    [[nodiscard]] CommandResult redo() override {
        if (!m_executed) {
            return execute();
        }
        m_applySelectionItems({}, false);
        return CommandResult::success("Selection cleared", true);
    }

private:
    ReadFn m_readSelection;
    ApplyItemsFn m_applySelectionItems;
    bool m_executed = false;
    std::vector<SelectionItem> m_beforeItems;
};

bool isSrgbSwapchainFormat(vk::Format format) {
    return format == vk::Format::eB8G8R8A8Srgb || format == vk::Format::eR8G8B8A8Srgb ||
           format == vk::Format::eA8B8G8R8SrgbPack32;
}

ImGuiKey glfwKeyToImGuiKey(int key) {
    switch (key) {
    case GLFW_KEY_TAB: return ImGuiKey_Tab;
    case GLFW_KEY_LEFT: return ImGuiKey_LeftArrow;
    case GLFW_KEY_RIGHT: return ImGuiKey_RightArrow;
    case GLFW_KEY_UP: return ImGuiKey_UpArrow;
    case GLFW_KEY_DOWN: return ImGuiKey_DownArrow;
    case GLFW_KEY_PAGE_UP: return ImGuiKey_PageUp;
    case GLFW_KEY_PAGE_DOWN: return ImGuiKey_PageDown;
    case GLFW_KEY_HOME: return ImGuiKey_Home;
    case GLFW_KEY_END: return ImGuiKey_End;
    case GLFW_KEY_INSERT: return ImGuiKey_Insert;
    case GLFW_KEY_DELETE: return ImGuiKey_Delete;
    case GLFW_KEY_BACKSPACE: return ImGuiKey_Backspace;
    case GLFW_KEY_SPACE: return ImGuiKey_Space;
    case GLFW_KEY_ENTER: return ImGuiKey_Enter;
    case GLFW_KEY_ESCAPE: return ImGuiKey_Escape;
    case GLFW_KEY_APOSTROPHE: return ImGuiKey_Apostrophe;
    case GLFW_KEY_COMMA: return ImGuiKey_Comma;
    case GLFW_KEY_MINUS: return ImGuiKey_Minus;
    case GLFW_KEY_PERIOD: return ImGuiKey_Period;
    case GLFW_KEY_SLASH: return ImGuiKey_Slash;
    case GLFW_KEY_SEMICOLON: return ImGuiKey_Semicolon;
    case GLFW_KEY_EQUAL: return ImGuiKey_Equal;
    case GLFW_KEY_LEFT_BRACKET: return ImGuiKey_LeftBracket;
    case GLFW_KEY_BACKSLASH: return ImGuiKey_Backslash;
    case GLFW_KEY_WORLD_1:
    case GLFW_KEY_WORLD_2: return ImGuiKey_Oem102;
    case GLFW_KEY_RIGHT_BRACKET: return ImGuiKey_RightBracket;
    case GLFW_KEY_GRAVE_ACCENT: return ImGuiKey_GraveAccent;
    case GLFW_KEY_CAPS_LOCK: return ImGuiKey_CapsLock;
    case GLFW_KEY_SCROLL_LOCK: return ImGuiKey_ScrollLock;
    case GLFW_KEY_NUM_LOCK: return ImGuiKey_NumLock;
    case GLFW_KEY_PRINT_SCREEN: return ImGuiKey_PrintScreen;
    case GLFW_KEY_PAUSE: return ImGuiKey_Pause;
    case GLFW_KEY_MENU: return ImGuiKey_Menu;
    case GLFW_KEY_KP_0: return ImGuiKey_Keypad0;
    case GLFW_KEY_KP_1: return ImGuiKey_Keypad1;
    case GLFW_KEY_KP_2: return ImGuiKey_Keypad2;
    case GLFW_KEY_KP_3: return ImGuiKey_Keypad3;
    case GLFW_KEY_KP_4: return ImGuiKey_Keypad4;
    case GLFW_KEY_KP_5: return ImGuiKey_Keypad5;
    case GLFW_KEY_KP_6: return ImGuiKey_Keypad6;
    case GLFW_KEY_KP_7: return ImGuiKey_Keypad7;
    case GLFW_KEY_KP_8: return ImGuiKey_Keypad8;
    case GLFW_KEY_KP_9: return ImGuiKey_Keypad9;
    case GLFW_KEY_KP_DECIMAL: return ImGuiKey_KeypadDecimal;
    case GLFW_KEY_KP_DIVIDE: return ImGuiKey_KeypadDivide;
    case GLFW_KEY_KP_MULTIPLY: return ImGuiKey_KeypadMultiply;
    case GLFW_KEY_KP_SUBTRACT: return ImGuiKey_KeypadSubtract;
    case GLFW_KEY_KP_ADD: return ImGuiKey_KeypadAdd;
    case GLFW_KEY_KP_ENTER: return ImGuiKey_KeypadEnter;
    case GLFW_KEY_KP_EQUAL: return ImGuiKey_KeypadEqual;
    case GLFW_KEY_LEFT_CONTROL: return ImGuiKey_LeftCtrl;
    case GLFW_KEY_RIGHT_CONTROL: return ImGuiKey_RightCtrl;
    case GLFW_KEY_LEFT_SHIFT: return ImGuiKey_LeftShift;
    case GLFW_KEY_RIGHT_SHIFT: return ImGuiKey_RightShift;
    case GLFW_KEY_LEFT_ALT: return ImGuiKey_LeftAlt;
    case GLFW_KEY_RIGHT_ALT: return ImGuiKey_RightAlt;
    case GLFW_KEY_LEFT_SUPER: return ImGuiKey_LeftSuper;
    case GLFW_KEY_RIGHT_SUPER: return ImGuiKey_RightSuper;
    default: break;
    }
    if (key >= GLFW_KEY_A && key <= GLFW_KEY_Z) {
        return static_cast<ImGuiKey>(ImGuiKey_A + (key - GLFW_KEY_A));
    }
    if (key >= GLFW_KEY_0 && key <= GLFW_KEY_9) {
        return static_cast<ImGuiKey>(ImGuiKey_0 + (key - GLFW_KEY_0));
    }
    if (key >= GLFW_KEY_F1 && key <= GLFW_KEY_F24) {
        return static_cast<ImGuiKey>(ImGuiKey_F1 + (key - GLFW_KEY_F1));
    }
    return ImGuiKey_None;
}

void injectImGuiModifiers(ImGuiIO& io, int mods) {
    io.AddKeyEvent(ImGuiMod_Ctrl, (mods & GLFW_MOD_CONTROL) != 0);
    io.AddKeyEvent(ImGuiMod_Shift, (mods & GLFW_MOD_SHIFT) != 0);
    io.AddKeyEvent(ImGuiMod_Alt, (mods & GLFW_MOD_ALT) != 0);
    io.AddKeyEvent(ImGuiMod_Super, (mods & GLFW_MOD_SUPER) != 0);
}

void framebufferResizeCallback(GLFWwindow* window, int width, int height) {
    if (auto* app = getAppFromWindow(window)) {
        app->handleFramebufferResize(static_cast<uint32_t>(std::max(width, 0)),
                                     static_cast<uint32_t>(std::max(height, 0)));
    }
}

void windowRefreshCallback(GLFWwindow* window) {
    if (auto* app = getAppFromWindow(window)) {
        app->handleWindowRefresh();
    }
}

void keyCallback(GLFWwindow* window, int key, int scancode, int action, int mods) {
    if (auto* app = getAppFromWindow(window)) {
        if (app->isInputLockedForTesting()) {
            return;
        }
        app->handleKey(key, scancode, action, mods);
    }
}

void cursorPosCallback(GLFWwindow* window, double xpos, double ypos) {
    auto* app = getAppFromWindow(window);
    if (!app || app->isInputLockedForTesting()) {
        return;
    }

    if (auto* imguiCtx = app->getImGuiContext()) {
        imguiCtx->clearSimulatedMousePos();
    }
    app->handleMouseMotion(xpos, ypos);
}

void cursorEnterCallback(GLFWwindow* window, int entered) {
    if (auto* app = getAppFromWindow(window)) {
        if (app->isInputLockedForTesting()) {
            return;
        }
        app->handleCursorEnter(entered == GLFW_TRUE);
    }
}

void scrollCallback(GLFWwindow* window, double /*xoffset*/, double yoffset) {
    auto* app = getAppFromWindow(window);
    if (!app || app->isInputLockedForTesting() || imguiWantsMouse()) {
        return;
    }

    app->handleMouseScroll(yoffset);
}

void mouseButtonCallback(GLFWwindow* window, int button, int action, int mods) {
    auto* app = getAppFromWindow(window);
    if (!app || app->isInputLockedForTesting()) {
        return;
    }

    if (action == GLFW_PRESS) {
        if (imguiBlocksViewportMousePress()) {
            return;
        }
        app->syncCursorPositionFromWindow();
    }

    app->handleMouseButton(button, action, mods);
}

void windowFocusCallback(GLFWwindow* window, int focused) {
    if (focused == GLFW_FALSE) {
        if (auto* app = getAppFromWindow(window)) {
            if (app->isInputLockedForTesting()) {
                return;
            }
            app->clearMouseDragState();
        }
    }
}

} // namespace

std::atomic<bool> Application::s_globalShutdownRequested{false};
Application* g_application = nullptr;

Application::Application() {
    m_animPlayer.setTimeCodeRange(0.0, 100.0, 24.0);
    m_animPlayer.setLooping(true);
    m_animPlayer.play();
    registerCommands();
}

Application::~Application() {
    shutdown();
}

void Application::shutdown() {
    m_running.store(false, std::memory_order_relaxed);

    if (m_context && m_context->isInitialized()) {
        m_context->waitIdleForShutdown();
    }

    m_imguiUI.reset();

    if (m_renderer) {
        m_renderer->setOverlayRenderCallback({});
        m_renderer->setSwapchainRecreatedCallback({});
        m_renderer->setPickResultCallback({});
    }

    if (m_imguiRenderer) {
        m_imguiRenderer->shutdown();
        m_imguiRenderer.reset();
    }

    if (m_imguiContext) {
        m_imguiContext->shutdown();
        m_imguiContext.reset();
    }

    if (m_renderer) {
        if (m_context && m_context->isInitialized()) {
            m_renderer->cleanup(*m_context);
        }
        m_renderer.reset();
    }

    m_scene.reset();
    m_camera.reset();

    if (m_context) {
        m_context->shutdown();
        m_context.reset();
    }

    destroyWindow();

    m_initialized = false;
    m_inFrameRender = false;
    m_simulatedMinimized = false;
    clearMouseDragState();
    resetDepthCycleState();
    m_pendingPickContexts.clear();
    m_commandHistory.clear();
    m_selection.clear();

    if (g_application == this) {
        g_application = nullptr;
    }
}

bool Application::initialize(const std::string& windowTitle, int width, int height, bool enableValidationLayers,
                             bool headless) {
    if (m_initialized) {
        SPDLOG_ERROR("Application already initialized");
        return false;
    }

    m_windowWidth = width;
    m_windowHeight = height;
    m_headless = headless;
    m_simulatedMinimized = false;
    m_deviceLostShutdown = false;
    m_renderedFrames = 0;

    if (!createWindow(windowTitle, width, height, headless)) {
        shutdown();
        return false;
    }

    m_context = std::make_unique<VulkanContext>();
    m_context->setPreferredPresentMode(m_presentModePreference);
    if (!m_context->initialize(m_window, enableValidationLayers)) {
        SPDLOG_ERROR("Failed to initialize Vulkan context");
        shutdown();
        return false;
    }

    m_renderer = std::make_unique<Renderer>();
    m_renderer->setGISettings(m_initialGISettings);
    m_renderer->setUpscalerConfig(m_upscalerConfig);
    m_renderer->setGpuSkinningEnabled(m_gpuSkinningEnabled);
    if (m_gpuCullingOverridden) {
        m_renderer->setGpuCullingEnabled(m_gpuCullingEnabled);
    }
    m_renderer->setMaterialXLiveShadersEnabled(m_mtlxLiveShadersEnabled);
    m_renderer->setVolumetricsEnabled(m_volumetricsEnabled);
    m_renderer->setAsyncComputeEnabled(m_asyncComputeEnabled);
    m_renderer->setMultithreadedRecording(m_mtRecordingEnabled);
    m_renderer->setShaderHotReloadEnabled(m_shaderHotReloadEnabled);
    if (m_maxTextureDimension > 0u) {
        m_renderer->setMaxTextureDimension(m_maxTextureDimension);
    }
    if (m_textureVramBudgetBytes > 0ull) {
        m_renderer->setTextureVramBudgetBytes(m_textureVramBudgetBytes);
    }
    m_renderer->setConvertExrAcesCgToLinearSrgb(m_convertExrAcesCgToLinearSrgb);

    if (!m_renderer->initialize(*m_context)) {
        SPDLOG_ERROR("Failed to initialize renderer");
        shutdown();
        return false;
    }
    m_gpuCullingEnabled = m_renderer->isGpuCullingEnabled();

    m_scene = std::make_unique<Scene>();
    m_scene->setGpuSkinningEnabled(m_gpuSkinningEnabled);

    m_camera = std::make_unique<Camera>();
    const vk::Extent2D swapExtent = m_context->getSwapchain().getExtent();
    m_camera->setViewportSize(swapExtent.width, swapExtent.height);
    m_renderer->setCamera(m_camera.get());

    const VulkanSwapchain& swapchain = m_context->getSwapchain();
    const bool srgbSwapchain = isSrgbSwapchainFormat(swapchain.getImageFormat());

    m_imguiContext = std::make_unique<ImGuiContext>();
    if (!m_imguiContext->initialize(m_window, m_iniPersistenceEnabled && !headless, srgbSwapchain)) {
        SPDLOG_ERROR("Failed to initialize ImGui context");
        shutdown();
        return false;
    }
    m_imguiContext->setInputLockedForTesting(m_inputLockedForTesting);

    const uint32_t imageCount = swapchain.getImageCount();
    const uint32_t minImageCount = std::max(swapchain.getMinImageCount(), 2u);

    m_imguiRenderer = std::make_unique<ImGuiRenderer>();
    if (!m_imguiRenderer->initialize(*m_context, swapchain.getRenderPass(), minImageCount, imageCount, 0)) {
        SPDLOG_ERROR("Failed to initialize ImGui renderer");
        shutdown();
        return false;
    }

    m_renderer->setOverlayRenderCallback([this](vk::CommandBuffer cmd) {
        if (m_imguiRenderer) {
            m_imguiRenderer->renderDrawData(cmd);
        }
    });
    m_renderer->setSwapchainRecreatedCallback(
        [this](vk::RenderPass renderPass, uint32_t minImgCount, uint32_t imgCount) {
            if (m_imguiRenderer) {
                m_imguiRenderer->onSwapchainRecreated(renderPass, minImgCount, imgCount);
            }
        });
    m_renderer->setSelectionOutlineEnabled(m_selectionOutlineEnabled);
    m_renderer->setPickResultCallback([this](const GpuPickResult& result) { handleGpuPickResult(result); });

    m_imguiUI = std::make_unique<ImGuiUI>();
    m_imguiUI->setLinearizeColorsForSrgb(srgbSwapchain);
    m_imguiUI->setSelectionOutlineEnabled(m_selectionOutlineEnabled);
    m_imguiUI->setRayTracingSupported(m_context->supportsRayTracing());
    m_imguiUI->setGpuDeviceName(m_context->getDeviceName());
    m_imguiUI->setGISettings(m_renderer->getGISettings());
    m_imguiUI->setUpscalerConfig(m_renderer->getUpscalerConfig());
    m_imguiUI->setGpuSkinningEnabled(m_gpuSkinningEnabled);
    m_imguiUI->setGpuCullingEnabled(m_gpuCullingEnabled);
    m_imguiUI->setMaterialXLiveShadersEnabled(m_mtlxLiveShadersEnabled);
    m_imguiUI->setVolumetricsEnabled(m_volumetricsEnabled);
    m_imguiUI->setAsyncComputeEnabled(m_asyncComputeEnabled);
    m_imguiUI->setMultithreadedRecording(m_mtRecordingEnabled);
    m_imguiUI->setShaderHotReloadEnabled(m_shaderHotReloadEnabled);
    if (m_uiPanelsCustomized) {
        m_imguiUI->showStats(m_initialShowStats);
        m_imguiUI->showGIControls(m_initialShowGI);
        m_imguiUI->showSceneOutliner(m_initialShowOutliner);
        m_imguiUI->showSkeletonInspector(m_initialShowSkeleton);
        m_imguiUI->showGpuProfiler(m_initialShowProfiler);
        if (m_initialShowOutliner) {
            m_imguiUI->setOutlinerAutoExpandDepth(2);
        }
    }
    if (!m_initialSelectedPrimPath.empty() && m_selection.empty()) {
        CommandArgs args;
        args["items"] = std::vector<SelectionItem>{SelectionItem{m_initialSelectedPrimPath, -1}};
        args["op"] = std::string("replace");
        args["reveal"] = true;
        (void)m_commandRegistry.invoke("selection.set", args, nullptr);
    } else if (!m_selection.empty()) {
        m_renderer->setSelection(m_selection);
        m_imguiUI->setSelection(m_selection, true);
    }
    setupUICallbacks();

    m_lastFrameTime = glfwGetTime();
    g_application = this;
    m_initialized = true;
    m_running.store(true, std::memory_order_relaxed);

    SPDLOG_INFO("Application initialized: {}x{} (validation={}, headless={}, RT={}, Upscaler={})", width, height,
                m_context->isValidationEnabled() ? "on" : "off", headless ? "on" : "off",
                m_renderer->isRayTracingActive() ? "active" : "fallback",
                TemporalUpscaler::getBackendName(m_renderer->getActiveUpscalerBackend()));
    return true;
}

bool Application::loadScene(const std::string& filePath) {
    return loadScene(filePath, m_sceneLoadOptions);
}

bool Application::loadScene(const std::string& filePath, const SceneLoadOptions& options) {
    if (!m_scene) {
        SPDLOG_ERROR("Scene not initialized");
        return false;
    }

    m_sceneLoadOptions = options;
    SPDLOG_INFO("Loading scene: {}", filePath);
    if (!m_scene->loadFromFile(filePath, options)) {
        SPDLOG_ERROR("Failed to load scene: {}", filePath);
        return false;
    }

    m_scene->setGpuSkinningEnabled(m_gpuSkinningEnabled);
    resetDepthCycleState();
    m_pendingPickContexts.clear();
    m_commandHistory.clear();

    // Synchronize AnimationPlayer range & FPS with loaded USD stage
    const double fps = (m_scene->getFps() > 0.0) ? m_scene->getFps() : 24.0;
    const double startTC = m_scene->getStartTimeCode();
    const double endTC = m_scene->getEndTimeCode();
    if (endTC > startTC) {
        m_animPlayer.setTimeCodeRange(startTC, endTC, fps);
    } else {
        m_animPlayer.setTimeCodeRange(0.0, 0.0, fps);
    }
    if (options.initialTimeCode.has_value()) {
        m_animPlayer.seekTimeCode(*options.initialTimeCode);
    }
    m_lastAppliedTimeCode = m_animPlayer.getCurrentTimeCode();
    m_hasAppliedTimeCode = true;

    if (m_imguiUI) {
        const auto uiStart = static_cast<float>(m_animPlayer.getStartTimeCode());
        const auto uiEnd = static_cast<float>(m_animPlayer.getEndTimeCode());
        m_imguiUI->setFrameRange(uiStart, std::max(uiEnd, uiStart + 1.0f));
        m_imguiUI->setCurrentFile(filePath);
    }

    if (m_renderer) {
        m_renderer->setScene(m_scene.get());
    }

    // Route initial --select-prim (or clean empty selection on new scene) through CommandRegistry
    if (!m_initialSelectedPrimPath.empty()) {
        const std::string initialPrim = std::exchange(m_initialSelectedPrimPath, {});
        m_selection.clear();
        CommandArgs args;
        args["items"] = std::vector<SelectionItem>{SelectionItem{initialPrim, -1}};
        args["op"] = std::string("replace");
        args["reveal"] = true;
        (void)m_commandRegistry.invoke("selection.set", args, nullptr);
    } else {
        applySelectionItems({}, false);
    }

    if (!m_scene->getCameras().empty()) {
        bool selected = false;
        if (!m_requestedCameraName.empty()) {
            selected = selectSceneCameraByPathOrName(m_requestedCameraName);
            if (!selected) {
                SPDLOG_WARN("Requested USD camera '{}' not found; falling back to camera [0]", m_requestedCameraName);
            }
        }
        if (!selected) {
            const int camIdx =
                (m_requestedCameraIndex >= 0 && std::cmp_less(m_requestedCameraIndex, m_scene->getCameras().size()))
                    ? m_requestedCameraIndex
                    : 0;
            selectSceneCamera(camIdx);
        }
    } else {
        m_activeCameraIndex = -1;
        frameSceneBounds();
    }

    refreshSceneUIState();
    return true;
}

bool Application::selectSceneCameraByPathOrName(const std::string& pathOrName) {
    if (!m_scene || pathOrName.empty()) {
        return false;
    }
    const SceneCamera* matched = m_scene->findCameraByPathOrName(pathOrName);
    if (!matched) {
        return false;
    }
    const auto& cameras = m_scene->getCameras();
    for (size_t i = 0; i < cameras.size(); ++i) {
        if (&cameras[i] == matched) {
            return selectSceneCamera(static_cast<int>(i));
        }
    }
    return false;
}

bool Application::selectSceneCamera(int index) {
    if (!m_scene || !m_camera) {
        return false;
    }
    const auto& cameras = m_scene->getCameras();
    if (cameras.empty()) {
        return false;
    }

    const int clamped = std::clamp(index, 0, static_cast<int>(cameras.size()) - 1);
    const SceneCamera& cam = cameras[static_cast<size_t>(clamped)];

    float focusDist = 5.0f;
    if (m_scene->getBounds().isValid()) {
        const glm::vec3 sceneCenter = 0.5f * (m_scene->getMinBounds() + m_scene->getMaxBounds());
        focusDist = glm::dot(sceneCenter - cam.position, cam.forward);
        if (!std::isfinite(focusDist) || focusDist < 0.5f) {
            focusDist = std::max(glm::length(sceneCenter - cam.position), 2.0f);
        }
    }
    if (!std::isfinite(focusDist)) {
        focusDist = 5.0f;
    }
    focusDist = std::clamp(focusDist, 0.5f, 100.0f);

    // Preserve exact authored UsdGeomCamera up vector (including subtle roll such as ALab renderCam ~0.8 deg).
    // Interactive Maya tumble will cleanly level the horizon to +Y once the user begins orbiting.
    glm::vec3 authoredUp(0.0f, 1.0f, 0.0f);
    const float upLen = glm::length(cam.up);
    if (std::isfinite(upLen) && upLen > 1e-6f) {
        const glm::vec3 normUp = cam.up / upLen;
        if (glm::length(glm::cross(cam.forward, normUp)) > 1e-4f) {
            authoredUp = normUp;
        }
    }
    m_camera->setUp(authoredUp);
    m_cameraHasAuthoredUp = (glm::length(authoredUp - glm::vec3(0.0f, 1.0f, 0.0f)) > 1e-4f);

    m_camera->setTarget(cam.position + cam.forward * focusDist);
    m_camera->setPosition(cam.position);

    const float fovY = std::clamp((std::isfinite(cam.fovYDegrees) && cam.fovYDegrees > 1e-3f) ? cam.fovYDegrees : 45.0f,
                                  10.0f, 150.0f);
    const float nearClip =
        (std::isfinite(cam.nearClip) && cam.nearClip > 1e-4f) ? std::max(cam.nearClip, 0.001f) : 0.01f;
    const float farClip = (std::isfinite(cam.farClip) && cam.farClip > nearClip + 0.1f)
                              ? std::max(cam.farClip, 100.0f)
                              : std::max(nearClip + 100.0f, 100.0f);
    if (m_renderer) {
        m_renderer->setCameraLens(fovY, nearClip, farClip);
        m_renderer->resetTemporalHistory();
    }

    m_activeCameraIndex = clamped;
    SPDLOG_INFO("Selected USD camera [{}] '{}' (pos=({:.2f},{:.2f},{:.2f}), fovY={:.2f} deg)", clamped, cam.name,
                cam.position.x, cam.position.y, cam.position.z, fovY);
    refreshSceneUIState();
    return true;
}

void Application::frameBounds(const Bounds& bounds) {
    if (!m_camera) {
        return;
    }
    if (!bounds.isValid()) {
        frameSceneBounds();
        return;
    }

    const glm::vec3 bMin = bounds.getMin();
    const glm::vec3 bMax = bounds.getMax();
    const float boundRadius = glm::length(bMax - bMin) * 0.5f;
    const float fovY = m_renderer ? m_renderer->getCameraFovY() : 45.0f;
    m_camera->frameBounds(bMin, bMax, fovY);
    m_cameraHasAuthoredUp = false;
    if (m_renderer) {
        const float nearClip = std::clamp(boundRadius * 0.01f, 0.0001f, 0.05f);
        const float farClip = std::max(boundRadius * 100.0f, 500.0f);
        m_renderer->setCameraLens(fovY, nearClip, farClip);
        m_renderer->resetTemporalHistory();
    }
}

void Application::frameSceneBounds() {
    if (!m_camera) {
        return;
    }

    if (m_scene && m_scene->isLoaded()) {
        frameBounds(m_scene->getBounds());
    } else {
        m_camera->reset();
        m_cameraHasAuthoredUp = false;
        if (m_renderer) {
            m_renderer->resetTemporalHistory();
        }
    }
}

void Application::resetCameraToSceneDefault() {
    if (m_scene && !m_scene->getCameras().empty()) {
        selectSceneCamera(m_activeCameraIndex >= 0 ? m_activeCameraIndex : 0);
    } else {
        frameSceneBounds();
    }
}

void Application::refreshSceneUIState() {
    if (!m_imguiUI || !m_scene) {
        return;
    }

    std::vector<std::string> camNames;
    camNames.reserve(m_scene->getCameras().size());
    for (size_t i = 0; i < m_scene->getCameras().size(); ++i) {
        const auto& c = m_scene->getCameras()[i];
        camNames.push_back("[" + std::to_string(i) + "] " + (c.name.empty() ? c.primPath : c.name));
    }
    m_imguiUI->setSceneCameras(camNames, m_activeCameraIndex);

    // Pure-STL VariantSets from Scene (zero <pxr/...> includes!)
    const auto& sceneVariantSets = m_scene->getVariantSets();
    std::vector<VariantSetUIInfo> uiVariants;
    uiVariants.reserve(sceneVariantSets.size());
    for (const auto& vs : sceneVariantSets) {
        if (!vs.variants.empty()) {
            uiVariants.push_back(VariantSetUIInfo{.primPath = vs.primPath,
                                                  .variantSetName = vs.variantSetName,
                                                  .variants = vs.variants,
                                                  .currentSelection = vs.currentSelection});
        }
    }
    m_imguiUI->setVariantSets(uiVariants);

    // Pure-STL Scene Outliner Hierarchy & Skeleton Inspector data
    m_imguiUI->setHierarchy(m_scene->getHierarchy());
    m_imguiUI->setSkeletonInspectors(m_scene->getSkeletonInspectors());
}

void Application::pushTelemetryToUI() {
    if (!m_imguiUI || !m_renderer) {
        return;
    }

    auto& info = m_imguiUI->mutableGpuTelemetry();
    const auto& srcTimings = m_renderer->getGpuPassTimings();
    info.passTimings.assign(srcTimings.begin(), srcTimings.end());
    info.totalGpuMs = m_renderer->getTotalGpuMs();
    info.profilerSupported = m_renderer->isGpuProfilerSupported();
    info.cullStats = m_renderer->getGpuCullStats();
    info.textureResidency = m_renderer->getTextureResidencyStats();
    info.dedicatedAsyncCompute = m_renderer->isUsingDedicatedComputeQueue();
    info.recorderWorkerCount = m_renderer->getRecorderWorkerCount();
    const vk::Extent2D renderExt = m_renderer->getInternalRenderExtent();
    info.renderWidth = renderExt.width;
    info.renderHeight = renderExt.height;
    if (m_context && m_context->isInitialized()) {
        const vk::Extent2D dispExt = m_context->getSwapchain().getExtent();
        info.displayWidth = dispExt.width;
        info.displayHeight = dispExt.height;
    } else {
        info.displayWidth = 0u;
        info.displayHeight = 0u;
    }
    info.volumeCount = m_renderer->getVolumeCount();
    info.shaderReloadCount = m_renderer->getShaderReloadCount();
    info.shaderReloadStatus.assign(m_renderer->getLastShaderReloadStatus());
}

void Application::setInitialUiPanels(bool stats, bool gi, bool outliner, bool skeleton, bool profiler) {
    m_uiPanelsCustomized = true;
    m_initialShowStats = stats;
    m_initialShowGI = gi;
    m_initialShowOutliner = outliner;
    m_initialShowSkeleton = skeleton;
    m_initialShowProfiler = profiler;

    if (m_imguiUI) {
        m_imguiUI->showStats(stats);
        m_imguiUI->showGIControls(gi);
        m_imguiUI->showSceneOutliner(outliner);
        m_imguiUI->showSkeletonInspector(skeleton);
        m_imguiUI->showGpuProfiler(profiler);
        if (outliner) {
            m_imguiUI->setOutlinerAutoExpandDepth(2);
        }
    }
}

void Application::setSelectedPrimPath(const std::string& primPath) {
    if (!m_initialized || !m_scene || !m_scene->isLoaded()) {
        m_initialSelectedPrimPath = primPath;
        if (primPath.empty()) {
            (void)m_commandRegistry.invoke("selection.clear", {}, nullptr);
        } else {
            CommandArgs args;
            args["items"] = std::vector<SelectionItem>{SelectionItem{primPath, -1}};
            args["op"] = std::string("replace");
            args["reveal"] = true;
            (void)m_commandRegistry.invoke("selection.set", args, nullptr);
        }
        return;
    }

    m_initialSelectedPrimPath.clear();
    resetDepthCycleState();
    if (primPath.empty()) {
        (void)m_commandRegistry.invoke("selection.clear", {}, &m_commandHistory);
    } else {
        CommandArgs args;
        args["items"] = std::vector<SelectionItem>{SelectionItem{primPath, -1}};
        args["op"] = std::string("replace");
        args["reveal"] = true;
        (void)m_commandRegistry.invoke("selection.set", args, &m_commandHistory);
    }
}

void Application::setSelection(const SelectionSet& selection, bool revealInOutliner) {
    resetDepthCycleState();
    CommandArgs args;
    args["items"] = selection.items();
    args["op"] = std::string("replace");
    args["reveal"] = revealInOutliner;
    CommandHistory* history = (m_initialized && m_scene && m_scene->isLoaded()) ? &m_commandHistory : nullptr;
    (void)m_commandRegistry.invoke("selection.set", args, history);
}

void Application::clearSelection() {
    resetDepthCycleState();
    (void)m_commandRegistry.invoke("selection.clear", {}, &m_commandHistory);
}

void Application::frameSelection() {
    (void)m_commandRegistry.invoke("selection.frame", {}, &m_commandHistory);
}

bool Application::undo() {
    resetDepthCycleState();
    const CommandResult res = m_commandHistory.undo();
    return res.ok && res.changed;
}

bool Application::redo() {
    resetDepthCycleState();
    const CommandResult res = m_commandHistory.redo();
    return res.ok && res.changed;
}

void Application::setSelectionOutlineEnabled(bool enabled) {
    m_selectionOutlineEnabled = enabled;
    if (m_renderer) {
        m_renderer->setSelectionOutlineEnabled(enabled);
    }
    if (m_imguiUI) {
        m_imguiUI->setSelectionOutlineEnabled(enabled);
    }
}

void Application::registerCommands() {
    {
        CommandDescriptor desc{};
        desc.id = "selection.set";
        desc.title = "Set Selection";
        desc.description = "Replace, add, toggle, or remove items in the viewport selection";
        desc.riskTier = RiskTier::ViewportOnly;
        desc.undoable = true;
        desc.params = {
            CommandParamSchema{.name = "items",
                               .type = CommandValueType::SelectionItems,
                               .required = false,
                               .description = "Canonical SelectionItem list",
                               .defaultValue = std::vector<SelectionItem>{}},
            CommandParamSchema{.name = "op",
                               .type = CommandValueType::String,
                               .required = false,
                               .description = "Set operation: replace, add, toggle, or remove",
                               .defaultValue = std::string("replace")},
            CommandParamSchema{.name = "reveal",
                               .type = CommandValueType::Bool,
                               .required = false,
                               .description = "Expand collapsed Outliner ancestors and scroll to primary item",
                               .defaultValue = false}};

        m_commandRegistry.registerCommand(
            std::move(desc), [this](const CommandArgs& args) -> std::unique_ptr<ICommand> {
                std::vector<SelectionItem> items;
                if (const auto* argItems = getCommandArgSelectionItems(args, "items")) {
                    items = *argItems;
                }
                const std::string opStr = getCommandArgString(args, "op", "replace");
                const bool reveal = getCommandArgBool(args, "reveal", false);
                return std::make_unique<SelectionSetCommand>(
                    [this]() -> const SelectionSet& { return m_selection; },
                    [this](std::span<const SelectionItem> nextItems, bool rev) { applySelectionItems(nextItems, rev); },
                    std::move(items), opStr, reveal);
            });
    }

    {
        CommandDescriptor desc{};
        desc.id = "selection.clear";
        desc.title = "Clear Selection";
        desc.description = "Clear all selected prims and PointInstancer sub-instances";
        desc.riskTier = RiskTier::ViewportOnly;
        desc.undoable = true;

        m_commandRegistry.registerCommand(std::move(desc), [this](const CommandArgs&) -> std::unique_ptr<ICommand> {
            return std::make_unique<SelectionClearCommand>(
                [this]() -> const SelectionSet& { return m_selection; },
                [this](std::span<const SelectionItem> nextItems, bool rev) { applySelectionItems(nextItems, rev); });
        });
    }

    {
        CommandDescriptor desc{};
        desc.id = "selection.frame";
        desc.title = "Frame Selection";
        desc.description = "Frame viewport camera around union bounds of active selection";
        desc.riskTier = RiskTier::ViewportOnly;
        desc.undoable = false;

        m_commandRegistry.registerCommand(std::move(desc), [this](const CommandArgs&) -> std::unique_ptr<ICommand> {
            return std::make_unique<CallbackCommand>("selection.frame", "Frame Selection", RiskTier::ViewportOnly,
                                                     [this]() -> CommandResult {
                                                         frameSelectionBoundsInternal();
                                                         return CommandResult::success("Framed selection", true);
                                                     });
        });
    }

    {
        CommandDescriptor desc{};
        desc.id = "render.set_mode";
        desc.title = "Set Render Mode";
        desc.description = "Switch active rendering gear (lumen, raytracer, pathtracer, openpbr, solid, wireframe)";
        desc.riskTier = RiskTier::ViewportOnly;
        desc.undoable = true;
        desc.params = {
            CommandParamSchema{.name = "mode",
                               .type = CommandValueType::String,
                               .required = true,
                               .description = "Render mode: lumen, raytracer, pathtracer, openpbr, solid, wireframe",
                               .defaultValue = {}}};

        m_commandRegistry.registerCommand(
            std::move(desc), [this](const CommandArgs& args) -> std::unique_ptr<ICommand> {
                std::string raw = getCommandArgString(args, "mode");
                std::string lower = raw;
                std::ranges::transform(lower, lower.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                std::optional<RenderMode> parsed;
                if (lower == "lumen" || lower == "lumengi" || lower == "lumen_gi" || lower == "lumen-gi" ||
                    lower == "hybrid" || lower == "hybridgi") {
                    parsed = RenderMode::LumenGI;
                } else if (lower == "raytracer" || lower == "ray_tracer" || lower == "ray-tracer" || lower == "rt") {
                    parsed = RenderMode::RayTracer;
                } else if (lower == "pathtracer" || lower == "path_tracer" || lower == "path-tracer" || lower == "pt") {
                    parsed = RenderMode::PathTracer;
                } else if (lower == "openpbr" || lower == "pbr") {
                    parsed = RenderMode::OpenPBR;
                } else if (lower == "solid") {
                    parsed = RenderMode::Solid;
                } else if (lower == "wireframe" || lower == "wire") {
                    parsed = RenderMode::Wireframe;
                }

                auto state = std::make_shared<std::pair<RenderMode, bool>>(getGISettings().renderMode, false);
                return std::make_unique<CallbackCommand>(
                    "render.set_mode", "Set Render Mode (" + raw + ")", RiskTier::ViewportOnly,
                    [this, parsed, raw, state]() -> CommandResult {
                        if (!parsed.has_value()) {
                            return CommandResult::failure("Unknown render mode: " + raw);
                        }
                        const RenderMode current = getGISettings().renderMode;
                        if (!state->second) {
                            state->first = current;
                            state->second = true;
                        }
                        if (current == *parsed) {
                            return CommandResult::noOp("Render mode unchanged");
                        }
                        setRenderMode(*parsed);
                        return CommandResult::success("Render mode set to " + raw, true);
                    },
                    [this, state]() -> CommandResult {
                        if (!state->second) {
                            return CommandResult::noOp();
                        }
                        setRenderMode(state->first);
                        return CommandResult::success("Restored previous render mode", true);
                    });
            });
    }

    {
        CommandDescriptor desc{};
        desc.id = "render.set_rt_params";
        desc.title = "Set RT / PT Parameters";
        desc.description = "Configure Ray Tracer / Path Tracer bounces, SPP, thermal sample cap, Russian Roulette, "
                           "SER, and firefly clamp";
        desc.riskTier = RiskTier::ViewportOnly;
        desc.undoable = true;
        desc.params = {CommandParamSchema{.name = "rt_max_bounces",
                                          .type = CommandValueType::Int64,
                                          .required = false,
                                          .description = "Ray Tracer max bounces [1..16]",
                                          .defaultValue = {}},
                       CommandParamSchema{.name = "rt_ao_samples",
                                          .type = CommandValueType::Int64,
                                          .required = false,
                                          .description = "Ray Tracer RTAO samples [1..16]",
                                          .defaultValue = {}},
                       CommandParamSchema{.name = "pt_max_bounces",
                                          .type = CommandValueType::Int64,
                                          .required = false,
                                          .description = "Path Tracer max bounces [1..32]",
                                          .defaultValue = {}},
                       CommandParamSchema{.name = "pt_samples_per_frame",
                                          .type = CommandValueType::Int64,
                                          .required = false,
                                          .description = "Path Tracer SPP per frame [1..64]",
                                          .defaultValue = {}},
                       CommandParamSchema{.name = "max_accumulated_samples",
                                          .type = CommandValueType::Int64,
                                          .required = false,
                                          .description = "Path Tracer thermal idle cap (0 = uncapped)",
                                          .defaultValue = {}},
                       CommandParamSchema{.name = "enable_russian_roulette",
                                          .type = CommandValueType::Bool,
                                          .required = false,
                                          .description = "Enable Path Tracer Russian Roulette",
                                          .defaultValue = {}},
                       CommandParamSchema{.name = "use_hardware_ser",
                                          .type = CommandValueType::Bool,
                                          .required = false,
                                          .description = "Enable Hardware SER .rgen when supported",
                                          .defaultValue = {}},
                       CommandParamSchema{.name = "firefly_clamp",
                                          .type = CommandValueType::Double,
                                          .required = false,
                                          .description = "Firefly clamp threshold (0 = unbiased)",
                                          .defaultValue = {}}};

        m_commandRegistry.registerCommand(
            std::move(desc), [this](const CommandArgs& args) -> std::unique_ptr<ICommand> {
                auto state = std::make_shared<std::pair<LumenGISettings, bool>>(getGISettings(), false);
                return std::make_unique<CallbackCommand>(
                    "render.set_rt_params", "Set RT / PT Parameters", RiskTier::ViewportOnly,
                    [this, args, state]() -> CommandResult {
                        const LumenGISettings before = getGISettings();
                        if (!state->second) {
                            state->first = before;
                            state->second = true;
                        }
                        LumenGISettings next = before;
                        if (const auto* v = findCommandArg(args, "rt_max_bounces"); v && v->asInt()) {
                            next.rtMaxBounces = static_cast<uint32_t>(std::clamp<int64_t>(*v->asInt(), 1, 16));
                        }
                        if (const auto* v = findCommandArg(args, "rt_ao_samples"); v && v->asInt()) {
                            next.rtAoSamples = static_cast<uint32_t>(std::clamp<int64_t>(*v->asInt(), 1, 16));
                        }
                        if (const auto* v = findCommandArg(args, "pt_max_bounces"); v && v->asInt()) {
                            next.ptMaxBounces = static_cast<uint32_t>(std::clamp<int64_t>(*v->asInt(), 1, 32));
                        }
                        if (const auto* v = findCommandArg(args, "pt_samples_per_frame"); v && v->asInt()) {
                            next.ptSamplesPerFrame = static_cast<uint32_t>(std::clamp<int64_t>(*v->asInt(), 1, 64));
                        }
                        if (const auto* v = findCommandArg(args, "max_accumulated_samples"); v && v->asInt()) {
                            next.maxAccumulatedSamples =
                                static_cast<uint32_t>(std::clamp<int64_t>(*v->asInt(), 0, 1000000));
                        }
                        if (const auto* v = findCommandArg(args, "enable_russian_roulette"); v && v->asBool()) {
                            next.ptEnableRussianRoulette = *v->asBool();
                        }
                        if (const auto* v = findCommandArg(args, "use_hardware_ser"); v && v->asBool()) {
                            next.ptUseHardwareSER = *v->asBool();
                        }
                        if (const auto* v = findCommandArg(args, "firefly_clamp"); v && v->asDouble()) {
                            const double clampVal = *v->asDouble();
                            if (!std::isfinite(clampVal) || clampVal < 0.0) {
                                return CommandResult::failure("firefly_clamp must be finite and >= 0");
                            }
                            next.ptFireflyClamp = static_cast<float>(std::min(clampVal, 100000.0));
                        }
                        const bool changed = (next.rtMaxBounces != before.rtMaxBounces) ||
                                             (next.rtAoSamples != before.rtAoSamples) ||
                                             (next.ptMaxBounces != before.ptMaxBounces) ||
                                             (next.ptSamplesPerFrame != before.ptSamplesPerFrame) ||
                                             (next.maxAccumulatedSamples != before.maxAccumulatedSamples) ||
                                             (next.ptEnableRussianRoulette != before.ptEnableRussianRoulette) ||
                                             (next.ptUseHardwareSER != before.ptUseHardwareSER) ||
                                             (std::abs(next.ptFireflyClamp - before.ptFireflyClamp) > 1e-6f);
                        if (!changed) {
                            return CommandResult::noOp("RT/PT parameters unchanged");
                        }
                        setGISettings(next);
                        return CommandResult::success("Updated RT/PT parameters", true);
                    },
                    [this, state]() -> CommandResult {
                        if (!state->second) {
                            return CommandResult::noOp();
                        }
                        setGISettings(state->first);
                        return CommandResult::success("Restored RT/PT parameters", true);
                    });
            });
    }

    {
        CommandDescriptor desc{};
        desc.id = "render.set_denoiser";
        desc.title = "Set Path Denoiser";
        desc.description = "Select Path Tracer live denoiser mode (svgf or off)";
        desc.riskTier = RiskTier::ViewportOnly;
        desc.undoable = true;
        desc.params = {CommandParamSchema{.name = "mode",
                                          .type = CommandValueType::String,
                                          .required = true,
                                          .description = "Denoiser mode: svgf (100% MIT SVGF/A-Trous) or off",
                                          .defaultValue = {}}};

        m_commandRegistry.registerCommand(
            std::move(desc), [this](const CommandArgs& args) -> std::unique_ptr<ICommand> {
                std::string raw = getCommandArgString(args, "mode");
                std::string lower = raw;
                std::ranges::transform(lower, lower.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                std::optional<PathDenoiserMode> parsed;
                if (lower == "svgf" || lower == "atrous" || lower == "mit" || lower == "on" || lower == "default") {
                    parsed = PathDenoiserMode::SvgfAtrous;
                } else if (lower == "off" || lower == "none" || lower == "raw") {
                    parsed = PathDenoiserMode::Off;
                }

                auto state = std::make_shared<std::pair<PathDenoiserMode, bool>>(getGISettings().ptDenoiserMode, false);
                return std::make_unique<CallbackCommand>(
                    "render.set_denoiser", "Set Path Denoiser (" + raw + ")", RiskTier::ViewportOnly,
                    [this, parsed, raw, state]() -> CommandResult {
                        if (!parsed.has_value()) {
                            return CommandResult::failure("Unknown path denoiser mode: " + raw);
                        }
                        const PathDenoiserMode current = getGISettings().ptDenoiserMode;
                        if (!state->second) {
                            state->first = current;
                            state->second = true;
                        }
                        if (current == *parsed) {
                            return CommandResult::noOp("Path denoiser unchanged");
                        }
                        setPathDenoiserMode(*parsed);
                        return CommandResult::success("Path denoiser set to " + raw, true);
                    },
                    [this, state]() -> CommandResult {
                        if (!state->second) {
                            return CommandResult::noOp();
                        }
                        setPathDenoiserMode(state->first);
                        return CommandResult::success("Restored previous path denoiser", true);
                    });
            });
    }

    {
        CommandDescriptor desc{};
        desc.id = "render.reset_accumulation";
        desc.title = "Reset Path Tracer Accumulation";
        desc.description = "Clear progressive Path Tracer sample accumulator and temporal history";
        desc.riskTier = RiskTier::ViewportOnly;
        desc.undoable = false;

        m_commandRegistry.registerCommand(std::move(desc), [this](const CommandArgs&) -> std::unique_ptr<ICommand> {
            return std::make_unique<CallbackCommand>("render.reset_accumulation", "Reset Path Tracer Accumulation",
                                                     RiskTier::ViewportOnly, [this]() -> CommandResult {
                                                         resetPathTracerAccumulation();
                                                         return CommandResult::success("Reset path tracer accumulation",
                                                                                       true);
                                                     });
        });
    }
}

void Application::applySelectionItems(std::span<const SelectionItem> items, bool revealInOutliner) {
    // Mutate m_selection in-place so m_selection.revision() stays strictly monotonic across undo/redo!
    if (items.empty()) {
        m_selection.clear();
    } else {
        m_selection.setItems(items);
    }
    if (m_renderer) {
        m_renderer->setSelection(m_selection);
    }
    if (m_imguiUI) {
        m_imguiUI->setSelection(m_selection, revealInOutliner);
    }
}

void Application::frameSelectionBoundsInternal() {
    if (!m_selection.empty() && m_scene && m_scene->isLoaded()) {
        const Bounds selBounds = m_scene->computeSelectionBounds(m_selection);
        if (selBounds.isValid()) {
            frameBounds(selBounds);
            return;
        }
    }
    frameSceneBounds();
}

void Application::setInputLockedForTesting(bool locked) {
    m_inputLockedForTesting = locked;
    if (m_imguiContext) {
        m_imguiContext->setInputLockedForTesting(locked);
    }
}

void Application::setGISettings(const LumenGISettings& settings) {
    m_initialGISettings = settings;
    if (m_renderer) {
        m_renderer->setGISettings(settings);
    }
    if (m_imguiUI) {
        m_imguiUI->setGISettings(settings);
    }
}

const LumenGISettings& Application::getGISettings() const {
    return m_renderer ? m_renderer->getGISettings() : m_initialGISettings;
}

void Application::setRenderMode(RenderMode mode) {
    m_initialGISettings.renderMode = mode;
    if (m_renderer) {
        m_renderer->setRenderMode(mode);
    }
    if (m_imguiUI) {
        m_imguiUI->setRenderMode(mode);
    }
}

void Application::setPathDenoiserMode(PathDenoiserMode mode) {
    m_initialGISettings.ptDenoiserMode = mode;
    if (m_renderer) {
        m_renderer->setPathDenoiserMode(mode);
    }
    if (m_imguiUI) {
        auto s = m_imguiUI->getGISettings();
        s.ptDenoiserMode = mode;
        m_imguiUI->setGISettings(s);
    }
}

void Application::resetPathTracerAccumulation() {
    if (m_renderer) {
        m_renderer->resetPathTracerAccumulation();
    }
}

void Application::setDebugView(DebugView view) {
    m_initialGISettings.debugView = view;
    if (m_renderer) {
        m_renderer->setDebugView(view);
    }
    if (m_imguiUI) {
        m_imguiUI->setDebugView(view);
    }
}

void Application::setTonemapMode(TonemapMode mode) {
    m_initialGISettings.tonemapMode = mode;
    if (m_renderer) {
        m_renderer->setTonemapMode(mode);
    }
    if (m_imguiUI) {
        m_imguiUI->setTonemapMode(mode);
    }
}

void Application::setForceDisableRT(bool disable) {
    m_initialGISettings.forceDisableRT = disable;
    if (m_renderer) {
        m_renderer->setForceDisableRT(disable);
    }
    if (m_imguiUI) {
        auto s = m_imguiUI->getGISettings();
        s.forceDisableRT = disable;
        m_imguiUI->setGISettings(s);
    }
}

void Application::setExposure(float exposure) {
    m_initialGISettings.exposure = std::clamp(exposure, 1e-5f, 1000.0f);
    if (m_renderer) {
        auto s = m_renderer->getGISettings();
        s.exposure = m_initialGISettings.exposure;
        m_renderer->setGISettings(s);
    }
    if (m_imguiUI) {
        auto s = m_imguiUI->getGISettings();
        s.exposure = m_initialGISettings.exposure;
        m_imguiUI->setGISettings(s);
    }
}

void Application::setUpscalerConfig(const UpscalerConfig& config) {
    m_upscalerConfig = config;
    m_upscalerConfig.renderScale = std::clamp(m_upscalerConfig.renderScale, 0.5f, 1.0f);
    m_upscalerConfig.sharpness = std::clamp(m_upscalerConfig.sharpness, 0.0f, 1.0f);
    if (m_renderer) {
        m_renderer->setUpscalerConfig(m_upscalerConfig);
    }
    if (m_imguiUI) {
        m_imguiUI->setUpscalerConfig(m_upscalerConfig);
    }
}

void Application::setGpuSkinningEnabled(bool enabled) {
    m_gpuSkinningEnabled = enabled;
    if (m_scene) {
        m_scene->setGpuSkinningEnabled(enabled);
    }
    if (m_renderer) {
        m_renderer->setGpuSkinningEnabled(enabled);
    }
    if (m_imguiUI) {
        m_imguiUI->setGpuSkinningEnabled(enabled);
    }
}

void Application::setGpuCullingEnabled(bool enabled) {
    m_gpuCullingOverridden = true;
    m_gpuCullingEnabled = enabled;
    if (m_renderer) {
        m_renderer->setGpuCullingEnabled(enabled);
    }
    if (m_imguiUI) {
        m_imguiUI->setGpuCullingEnabled(enabled);
    }
}

void Application::setMaterialXLiveShadersEnabled(bool enabled) {
    m_mtlxLiveShadersEnabled = enabled;
    if (m_renderer) {
        m_renderer->setMaterialXLiveShadersEnabled(enabled);
    }
    if (m_imguiUI) {
        m_imguiUI->setMaterialXLiveShadersEnabled(enabled);
    }
}

void Application::setVolumetricsEnabled(bool enabled) {
    m_volumetricsEnabled = enabled;
    if (m_renderer) {
        m_renderer->setVolumetricsEnabled(enabled);
    }
    if (m_imguiUI) {
        m_imguiUI->setVolumetricsEnabled(enabled);
    }
}

void Application::setAsyncComputeEnabled(bool enabled) {
    m_asyncComputeEnabled = enabled;
    if (m_renderer) {
        m_renderer->setAsyncComputeEnabled(enabled);
    }
    if (m_imguiUI) {
        m_imguiUI->setAsyncComputeEnabled(enabled);
    }
}

void Application::setMultithreadedRecording(bool enabled) {
    m_mtRecordingEnabled = enabled;
    if (m_renderer) {
        m_renderer->setMultithreadedRecording(enabled);
    }
    if (m_imguiUI) {
        m_imguiUI->setMultithreadedRecording(enabled);
    }
}

void Application::setShaderHotReloadEnabled(bool enabled) {
    m_shaderHotReloadEnabled = enabled;
    if (m_renderer) {
        m_renderer->setShaderHotReloadEnabled(enabled);
    }
    if (m_imguiUI) {
        m_imguiUI->setShaderHotReloadEnabled(enabled);
    }
}

void Application::setMaxTextureDimension(uint32_t maxDim) {
    m_maxTextureDimension = maxDim;
    if (m_renderer && maxDim > 0u) {
        m_renderer->setMaxTextureDimension(maxDim);
    }
}

void Application::setTextureVramBudgetBytes(uint64_t bytes) {
    m_textureVramBudgetBytes = bytes;
    if (m_renderer && bytes > 0ull) {
        m_renderer->setTextureVramBudgetBytes(bytes);
    }
}

void Application::setConvertExrAcesCgToLinearSrgb(bool enabled) {
    m_convertExrAcesCgToLinearSrgb = enabled;
    if (m_renderer) {
        m_renderer->setConvertExrAcesCgToLinearSrgb(enabled);
    }
}

void Application::setRequestedCameraIndex(int index) {
    m_requestedCameraIndex = std::max(0, index);
    m_requestedCameraName.clear();
    if (m_scene && m_scene->isLoaded() && !m_scene->getCameras().empty()) {
        selectSceneCamera(m_requestedCameraIndex);
    }
}

void Application::setRequestedCameraName(const std::string& pathOrName) {
    m_requestedCameraName = pathOrName;
    if (!pathOrName.empty() && m_scene && m_scene->isLoaded() && !m_scene->getCameras().empty()) {
        selectSceneCameraByPathOrName(m_requestedCameraName);
    }
}

void Application::logDiagnosticsSummary() const {
    const LumenGIStats gi = m_renderer ? m_renderer->getGIStats() : LumenGIStats{};
    const TextureResidencyStats tex = m_renderer ? m_renderer->getTextureResidencyStats() : TextureResidencyStats{};
    constexpr double kToMB = 1.0 / (1024.0 * 1024.0);
    const double texVramMB = static_cast<double>(tex.vramUsageBytes) * kToMB;
    const double geoBlasMB = static_cast<double>(gi.geometryVramBytes + gi.accelStructVramBytes) * kToMB;
    const double totalVmaMB = m_context ? (static_cast<double>(m_context->getVmaAllocatedBytes()) * kToMB) : 0.0;
    const uint32_t vmaAllocs = m_context ? m_context->getVmaAllocationCount() : 0u;
    const uint64_t waitIdles = m_context ? m_context->getWaitIdleCount() : 0ull;
    const uint64_t singleTimeSubmits = m_context ? m_context->getSingleTimeSubmitCount() : 0ull;
    const uint64_t graphicsSubmits = m_context ? m_context->getGraphicsSubmitCount() : 0ull;
    const uint64_t fenceTimeouts = m_context ? m_context->getFenceTimeoutCount() : 0ull;
    const bool deviceLost = m_deviceLostShutdown || (m_context && m_context->isDeviceLost());
    const double peakRssMB = queryPeakRssMB();
    const uint32_t valErrors = m_context ? m_context->getValidationErrorCount() : 0u;

    std::string gpuBreakdown;
    if (m_renderer && m_renderer->isGpuProfilerSupported()) {
        const auto& passes = m_renderer->getGpuPassTimings();
        const double totalGpuMs = m_renderer->getTotalGpuMs();
        if (!passes.empty() || totalGpuMs > 0.0) {
            gpuBreakdown = fmt::format(" gpuTotal={:.2f} ms [", totalGpuMs);
            for (size_t i = 0; i < passes.size(); ++i) {
                if (i > 0u)
                    gpuBreakdown += ", ";
                gpuBreakdown += fmt::format("{}={:.2f}", passes[i].name, passes[i].durationMs);
            }
            gpuBreakdown += "]";
        }
    }

    SPDLOG_INFO("[Diagnostics] prototypes={} instances={} triangles={} (protoTris={}) "
                "textures={} (udimSets={} udimTiles={} droppedMips={}) "
                "texVRAM={:.2f} MB geo+BLAS={:.2f} MB totalVMA={:.2f} MB vmaAllocs={} "
                "peakRSS={:.2f} MB avgFrame={:.2f} ms (firstFrame={:.2f} ms){} frames={} "
                "waitIdle={} singleTimeSubmits={} graphicsSubmits={} fenceTimeouts={} "
                "tlasAllocs={} tlasInPlace={} blasRefits={} blasCleanRebuilds={} lightUploads={} "
                "deviceLost={} validationErrors={}",
                gi.prototypeCount, gi.instanceCount, gi.triangleCount, gi.prototypeTriangleCount, gi.textureCount,
                gi.udimSetCount, gi.udimTileCount, tex.droppedMipLevels, texVramMB, geoBlasMB, totalVmaMB, vmaAllocs,
                peakRssMB, m_avgFrameTimeMs, m_firstFrameTimeMs, gpuBreakdown, m_renderedFrames, waitIdles,
                singleTimeSubmits, graphicsSubmits, fenceTimeouts, gi.tlasAllocationCount, gi.tlasInPlaceRebuildCount,
                gi.blasRefitCount, gi.blasPeriodicRebuildCount, gi.lightUploadCount, deviceLost ? 1 : 0, valErrors);
}

void Application::run() {
    if (!m_initialized) {
        SPDLOG_ERROR("Application not initialized");
        return;
    }

    mainLoop();
}

bool Application::stepSingleFrame(float fixedDeltaTime) {
    return renderFrameInternal(fixedDeltaTime, /*pollEvents=*/true, nullptr);
}

double Application::getCurrentTime() const {
    return m_animPlayer.getCurrentTimeSeconds();
}

void Application::setPlaybackSpeed(float speed) {
    if (!std::isfinite(speed)) {
        return;
    }
    m_animPlayer.setSpeed(static_cast<double>(std::clamp(speed, -10.0f, 10.0f)));
}

void Application::setPlaying(bool playing) {
    if (playing) {
        m_animPlayer.play();
    } else {
        m_animPlayer.pause();
        // Flush pending transform & dynamic vertex motion immediately so even the exact
        // ImGui Pause click-frame renders zero resting motion vectors (Issue #3 / RC-NEW-2).
        // If animation already advanced earlier in this same frame (t1 -> t2 before ImGui Pause click),
        // also reset temporal history so pose t2 with zero motion never ghosts t1's history!
        if (m_scene && m_scene->isLoaded()) {
            (void)m_scene->clearTransformMotionHistory(/*suppressDynamicVertexMotion=*/true);
        }
        if (m_timeChangedThisFrame && m_renderer) {
            m_renderer->resetTemporalHistory();
        }
    }
}

void Application::togglePlayback() {
    m_animPlayer.togglePlayback();
    if (!m_animPlayer.isPlaying()) {
        if (m_scene && m_scene->isLoaded()) {
            (void)m_scene->clearTransformMotionHistory(/*suppressDynamicVertexMotion=*/true);
        }
        if (m_timeChangedThisFrame && m_renderer) {
            m_renderer->resetTemporalHistory();
        }
    }
    SPDLOG_INFO("Animation {}", m_animPlayer.isPlaying() ? "playing" : "paused");
}

void Application::seekFrame(double frame) {
    if (!std::isfinite(frame)) {
        return;
    }
    m_animPlayer.seekTimeCode(frame);
    m_animPlayer.pause();
    const double tc = m_animPlayer.getCurrentTimeCode();
    if (m_scene && m_scene->isLoaded() && m_animPlayer.hasAnimation()) {
        const bool timeChanged = !m_hasAppliedTimeCode || (std::abs(tc - m_lastAppliedTimeCode) > 1e-6);
        m_scene->updateAnimationAtTimeCode(tc);
        // Discontinuous timeline seek: clear prevTransform so jumping across frames never emits
        // a multi-frame teleport velocity spike, and reset temporal history on frame change.
        (void)m_scene->clearTransformMotionHistory(/*suppressDynamicVertexMotion=*/true);
        m_lastAppliedTimeCode = tc;
        m_hasAppliedTimeCode = true;
        if (timeChanged && m_renderer) {
            m_renderer->resetTemporalHistory();
        }
        if (timeChanged && m_imguiUI && !m_scene->getSkeletonInspectors().empty()) {
            m_imguiUI->setSkeletonInspectors(m_scene->getSkeletonInspectors());
        }
    }
}

void Application::stepFrames(int delta) {
    m_animPlayer.stepFrames(delta);
    m_animPlayer.pause();
    const double tc = m_animPlayer.getCurrentTimeCode();
    if (m_scene && m_scene->isLoaded() && m_animPlayer.hasAnimation()) {
        const bool timeChanged = !m_hasAppliedTimeCode || (std::abs(tc - m_lastAppliedTimeCode) > 1e-6);
        m_scene->updateAnimationAtTimeCode(tc);
        // Discontinuous frame step while paused: clear teleport velocity & reset temporal history.
        (void)m_scene->clearTransformMotionHistory(/*suppressDynamicVertexMotion=*/true);
        m_lastAppliedTimeCode = tc;
        m_hasAppliedTimeCode = true;
        if (timeChanged && m_renderer) {
            m_renderer->resetTemporalHistory();
        }
        if (timeChanged && m_imguiUI && !m_scene->getSkeletonInspectors().empty()) {
            m_imguiUI->setSkeletonInspectors(m_scene->getSkeletonInspectors());
        }
    }
}

void Application::previousFrame() {
    stepFrames(-1);
}

void Application::nextFrame() {
    stepFrames(1);
}

void Application::openFileDialog() {
    if (m_imguiUI) {
        m_imguiUI->showFileLoader();
    }
}

void Application::setWireframeMode(bool enabled) {
    if (enabled) {
        m_initialGISettings.renderMode = RenderMode::Wireframe;
    }
    if (m_renderer) {
        m_renderer->setWireframeMode(enabled);
    }
    if (m_imguiUI) {
        m_imguiUI->setWireframeMode(enabled);
    }
}

void Application::handleFramebufferResize(uint32_t width, uint32_t height) {
    m_windowWidth = static_cast<int>(width);
    m_windowHeight = static_cast<int>(height);
    m_simulatedMinimized = (width == 0u || height == 0u);
    if (m_camera && width > 0u && height > 0u) {
        m_camera->setViewportSize(width, height);
    }
    if (m_renderer) {
        m_renderer->notifyFramebufferResized(width, height);
    }
}

void Application::handleWindowRefresh() {
    if (!m_initialized || m_headless || m_inFrameRender || m_simulatedMinimized ||
        !m_running.load(std::memory_order_relaxed) || s_globalShutdownRequested.load(std::memory_order_relaxed)) {
        return;
    }

    renderFrameInternal(0.0f, /*pollEvents=*/false, nullptr);
}

void Application::handleKey(int key, int /*scancode*/, int action, int mods) {
    if (action == GLFW_PRESS && key == GLFW_KEY_F4 && (mods & GLFW_MOD_ALT) != 0) {
        requestShutdown();
        if (m_window) {
            glfwSetWindowShouldClose(m_window, GLFW_TRUE);
        }
        return;
    }

    if (action == GLFW_PRESS && key == GLFW_KEY_Q && (mods & GLFW_MOD_CONTROL) != 0) {
        if (!imguiWantsTextInput()) {
            requestShutdown();
            if (m_window) {
                glfwSetWindowShouldClose(m_window, GLFW_TRUE);
            }
        }
        return;
    }

    if (action == GLFW_PRESS && key == GLFW_KEY_O && (mods & GLFW_MOD_CONTROL) != 0) {
        if (!imguiWantsTextInput()) {
            openFileDialog();
        }
        return;
    }

    if (imguiBlocksViewportHotkeys()) {
        return;
    }

    if (action == GLFW_PRESS && (mods & GLFW_MOD_CONTROL) != 0) {
        if (key == GLFW_KEY_Z) {
            if ((mods & GLFW_MOD_SHIFT) != 0) {
                redo();
            } else {
                undo();
            }
            return;
        }
        if (key == GLFW_KEY_Y) {
            redo();
            return;
        }
    }

    const bool hasModifierChord = (mods & (GLFW_MOD_CONTROL | GLFW_MOD_ALT)) != 0;

    if (action == GLFW_PRESS || action == GLFW_REPEAT) {
        switch (key) {
        case GLFW_KEY_ESCAPE:
            if (action == GLFW_PRESS) {
                // Non-quitting layered Esc (Maya / Houdini / Blender standard):
                // 1) Dismiss active popup/menu/dialog (popups already handled by ImGui above)
                if (m_imguiUI && m_imguiUI->dismissActiveDialog()) {
                    break;
                }
                // 2) Cancel active marquee drag without mutating selection
                if (m_marqueeActive || m_lmbSelectPending) {
                    cancelActiveMarquee();
                    break;
                }
                // 3) Clear non-empty selection (undoable via CommandHistory)
                if (!m_selection.empty()) {
                    clearSelection();
                    break;
                }
                // Esc NEVER quits the application (use Ctrl+Q, Alt+F4, or File -> Exit)
            }
            break;
        case GLFW_KEY_Q:
            if (action == GLFW_PRESS && !hasModifierChord) {
                setActiveTool(ViewportTool::Select);
            }
            break;
        case GLFW_KEY_SPACE:
            if (action == GLFW_PRESS) {
                togglePlayback();
            }
            break;
        case GLFW_KEY_F:
            if (action == GLFW_PRESS && !hasModifierChord) {
                frameSelection();
            }
            break;
        case GLFW_KEY_A:
            if (action == GLFW_PRESS && !hasModifierChord) {
                frameSceneBounds();
            }
            break;
        case GLFW_KEY_HOME:
            if (action == GLFW_PRESS) {
                resetCameraToSceneDefault();
            }
            break;
        case GLFW_KEY_LEFT: previousFrame(); break;
        case GLFW_KEY_RIGHT: nextFrame(); break;
        default: break;
        }
    }
}

bool Application::createWindow(const std::string& title, int width, int height, bool headless) {
    if (!glfwInit()) {
        SPDLOG_ERROR("Failed to initialize GLFW");
        return false;
    }
    m_glfwInitialized = true;

    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
    glfwWindowHint(GLFW_VISIBLE, headless ? GLFW_FALSE : GLFW_TRUE);

    m_window = glfwCreateWindow(width, height, title.c_str(), nullptr, nullptr);
    if (!m_window) {
        SPDLOG_ERROR("Failed to create GLFW window");
        return false;
    }

    glfwSetWindowUserPointer(m_window, this);
    glfwSetFramebufferSizeCallback(m_window, framebufferResizeCallback);
    glfwSetWindowRefreshCallback(m_window, windowRefreshCallback);
    glfwSetKeyCallback(m_window, keyCallback);
    glfwSetCursorPosCallback(m_window, cursorPosCallback);
    glfwSetCursorEnterCallback(m_window, cursorEnterCallback);
    glfwSetScrollCallback(m_window, scrollCallback);
    glfwSetMouseButtonCallback(m_window, mouseButtonCallback);
    glfwSetWindowFocusCallback(m_window, windowFocusCallback);

    SPDLOG_INFO("Window created: {}x{} (headless={}, resizable=true)", width, height, headless ? "true" : "false");
    return true;
}

void Application::destroyWindow() {
    if (m_window) {
        glfwDestroyWindow(m_window);
        m_window = nullptr;
    }
    if (m_glfwInitialized) {
        glfwTerminate();
        m_glfwInitialized = false;
    }
}

bool Application::renderFrameInternal(float fixedDeltaTime, bool pollEvents, bool* outSkippedMinimized) {
    if (outSkippedMinimized) {
        *outSkippedMinimized = false;
    }

    if (!m_initialized || !m_window || m_inFrameRender) {
        return false;
    }

    if (m_context && m_context->isDeviceLost()) {
        m_deviceLostShutdown = true;
        m_running.store(false, std::memory_order_relaxed);
        return false;
    }

    if (!m_running.load(std::memory_order_relaxed) || s_globalShutdownRequested.load(std::memory_order_relaxed) ||
        glfwWindowShouldClose(m_window)) {
        return false;
    }

    m_inFrameRender = true;
    struct RenderGuard {
        bool& flag;
        ~RenderGuard() { flag = false; }
    } guard{m_inFrameRender};

    if (pollEvents) {
        glfwPollEvents();

        if (!m_running.load(std::memory_order_relaxed) || s_globalShutdownRequested.load(std::memory_order_relaxed) ||
            glfwWindowShouldClose(m_window)) {
            return false;
        }
    }

    int fbWidth = 0;
    int fbHeight = 0;
    glfwGetFramebufferSize(m_window, &fbWidth, &fbHeight);
    if (m_simulatedMinimized || fbWidth <= 0 || fbHeight <= 0) {
        m_lastFrameTime = glfwGetTime();
        if (outSkippedMinimized) {
            *outSkippedMinimized = true;
        }
        return true;
    }

    if (m_renderer && m_renderer->isMinimized()) {
        handleFramebufferResize(static_cast<uint32_t>(fbWidth), static_cast<uint32_t>(fbHeight));
    }

    const double now = glfwGetTime();
    if (fixedDeltaTime > 0.0f) {
        m_deltaTime = std::clamp(fixedDeltaTime, 0.0f, 0.25f);
    } else {
        m_deltaTime = std::clamp(static_cast<float>(now - m_lastFrameTime), 0.0f, 0.25f);
    }
    m_lastFrameTime = now;
    m_elapsedTime += m_deltaTime;

    if (m_animPlayer.hasAnimation()) {
        m_animPlayer.update(static_cast<double>(m_deltaTime));
    }

    m_timeChangedThisFrame = false;
    const double animTime = getCurrentTime();
    if (m_scene && m_scene->isLoaded() && m_animPlayer.hasAnimation()) {
        const double tc = m_animPlayer.getCurrentTimeCode();
        const bool timeChanged = !m_hasAppliedTimeCode || (std::abs(tc - m_lastAppliedTimeCode) > 1e-6);
        if (timeChanged) {
            const double prevTc = m_lastAppliedTimeCode;
            const double speed = m_animPlayer.getSpeed();
            const bool loopWrapped = m_hasAppliedTimeCode && m_animPlayer.isPlaying() && m_animPlayer.isLooping() &&
                                     ((speed > 0.0 && tc < prevTc - 1e-6) || (speed < 0.0 && tc > prevTc + 1e-6));
            m_scene->updateAnimationAtTimeCode(tc);
            m_timeChangedThisFrame = true;
            if (loopWrapped) {
                // Discontinuous timeline loop wrap (end -> start or reverse start -> end):
                // suppress giant wrap-around velocity spike and reset temporal history cleanly.
                (void)m_scene->clearTransformMotionHistory(/*suppressDynamicVertexMotion=*/true);
                if (m_renderer) {
                    m_renderer->resetTemporalHistory();
                }
            }
            m_lastAppliedTimeCode = tc;
            m_hasAppliedTimeCode = true;
            if (m_imguiUI && !m_scene->getSkeletonInspectors().empty()) {
                m_imguiUI->setSkeletonInspectors(m_scene->getSkeletonInspectors());
            }
        } else {
            // Resting / paused frame: clear CPU resting transform motion history without bumping
            // m_transformRevision (SceneGpuBridge's zero-TLAS fast path flushes GPU prevModel).
            (void)m_scene->clearTransformMotionHistory(/*suppressDynamicVertexMotion=*/false);
        }
    }

    if (m_imguiUI) {
        m_imguiUI->setPlaying(m_animPlayer.isPlaying());
        m_imguiUI->setCurrentFrame(static_cast<float>(m_animPlayer.getCurrentTimeCode()));
        m_imguiUI->setPlaybackSpeed(static_cast<float>(m_animPlayer.getSpeed()));
        m_imguiUI->setLoop(m_animPlayer.isLooping());
        m_imguiUI->setSelectionOutlineEnabled(m_selectionOutlineEnabled);
        m_imguiUI->setUndoRedoState(m_commandHistory.canUndo(), m_commandHistory.undoLabel(),
                                    m_commandHistory.canRedo(), m_commandHistory.redoLabel());
        m_imguiUI->setMarqueeOverlay(MarqueeOverlayState{.active = m_marqueeActive,
                                                         .x0 = static_cast<float>(m_lmbPressX),
                                                         .y0 = static_cast<float>(m_lmbPressY),
                                                         .x1 = static_cast<float>(m_lmbCurrentX),
                                                         .y1 = static_cast<float>(m_lmbCurrentY),
                                                         .op = m_pendingSelectOp});
        if (m_renderer) {
            m_imguiUI->setGISettings(m_renderer->getGISettings());
            m_imguiUI->setGIStats(m_renderer->getGIStats());
            m_imguiUI->setUpscalerConfig(m_renderer->getUpscalerConfig());
            m_imguiUI->setGpuSkinningEnabled(m_renderer->isGpuSkinningEnabled());
            m_imguiUI->setGpuCullingEnabled(m_renderer->isGpuCullingEnabled());
            m_imguiUI->setMaterialXLiveShadersEnabled(m_renderer->isMaterialXLiveShadersEnabled());
            m_imguiUI->setVolumetricsEnabled(m_renderer->isVolumetricsEnabled());
            m_imguiUI->setAsyncComputeEnabled(m_renderer->isAsyncComputeEnabled());
            m_imguiUI->setMultithreadedRecording(m_renderer->isMultithreadedRecording());
            m_imguiUI->setShaderHotReloadEnabled(m_renderer->isShaderHotReloadEnabled());
            pushTelemetryToUI();
        }
    }

    if (m_imguiRenderer) {
        m_imguiRenderer->newFrame();
    }
    if (m_imguiContext) {
        m_imguiContext->newFrame(fixedDeltaTime);
    }
    if (m_imguiUI) {
        m_imguiUI->render();
    }
    if (m_imguiContext) {
        m_imguiContext->render();
    }

    bool renderOk = true;
    if (m_renderer && m_context) {
        const bool animPlaying =
            m_animPlayer.hasAnimation() && m_animPlayer.isPlaying() && (std::abs(m_animPlayer.getSpeed()) > 1e-6);
        m_renderer->setAnimationPlaying(animPlaying);
        renderOk = m_renderer->render(*m_context, static_cast<float>(animTime));
    }

    if (!renderOk || (m_context && m_context->isDeviceLost())) {
        if (m_context && m_context->isDeviceLost()) {
            m_deviceLostShutdown = true;
        }
        m_running.store(false, std::memory_order_relaxed);
        return false;
    }

    ++m_renderedFrames;
    return true;
}

void Application::mainLoop() {
    m_lastFrameTime = glfwGetTime();
    m_renderedFrames = 0;
    m_firstFrameTimeMs = 0.0;
    m_avgFrameTimeMs = 0.0;
    m_deviceLostShutdown = false;
    double steadyTotalFrameMs = 0.0;

    const double heartbeatSec = resolvePositiveEnvDouble("USD_VK_HEARTBEAT_SEC", 0.5, 3600.0);
    const double frameSleepMsRaw = resolvePositiveEnvDouble("USD_VK_FRAME_SLEEP_MS", 0.5, 5000.0);
    const int64_t frameSleepMs = static_cast<int64_t>(std::llround(frameSleepMsRaw));
    auto lastHeartbeat = std::chrono::steady_clock::now();

    while (m_running.load(std::memory_order_relaxed) && !s_globalShutdownRequested.load(std::memory_order_relaxed) &&
           m_window != nullptr && !glfwWindowShouldClose(m_window)) {
        const auto frameStart = std::chrono::steady_clock::now();
        bool skippedMinimized = false;
        if (!renderFrameInternal(0.0f, /*pollEvents=*/true, &skippedMinimized)) {
            break;
        }

        if (skippedMinimized) {
            glfwWaitEventsTimeout(0.05);
            continue;
        }

        const auto frameEnd = std::chrono::steady_clock::now();
        const double frameMs = std::chrono::duration<double, std::milli>(frameEnd - frameStart).count();
        if (m_renderedFrames == 1u) {
            m_firstFrameTimeMs = frameMs;
            m_avgFrameTimeMs = frameMs;
        } else if (m_renderedFrames > 1u) {
            steadyTotalFrameMs += frameMs;
            m_avgFrameTimeMs = steadyTotalFrameMs / static_cast<double>(m_renderedFrames - 1u);
        }

        if (heartbeatSec > 0.0) {
            const double sinceHeartbeat = std::chrono::duration<double>(frameEnd - lastHeartbeat).count();
            if (sinceHeartbeat >= heartbeatSec) {
                const LumenGIStats gi = m_renderer ? m_renderer->getGIStats() : LumenGIStats{};
                const double vmaMB =
                    m_context ? (static_cast<double>(m_context->getVmaAllocatedBytes()) / (1024.0 * 1024.0)) : 0.0;
                const uint32_t vmaAllocs = m_context ? m_context->getVmaAllocationCount() : 0u;
                const double rssMB = queryCurrentRssMB();
                const uint64_t waitIdles = m_context ? m_context->getWaitIdleCount() : 0ull;
                const uint64_t stSubmits = m_context ? m_context->getSingleTimeSubmitCount() : 0ull;
                SPDLOG_INFO("[Heartbeat] frame={} vmaMB={:.2f} vmaAllocs={} rssMB={:.2f} waitIdle={} "
                            "singleTimeSubmits={} tlasAllocs={} tlasInPlace={} blasCleanRebuilds={} lightUploads={}",
                            m_renderedFrames, vmaMB, vmaAllocs, rssMB, waitIdles, stSubmits, gi.tlasAllocationCount,
                            gi.tlasInPlaceRebuildCount, gi.blasPeriodicRebuildCount, gi.lightUploadCount);
                if (auto logger = spdlog::default_logger()) {
                    logger->flush();
                }
                lastHeartbeat = frameEnd;
            }
        }

        if (m_maxFrames > 0 && m_renderedFrames >= m_maxFrames) {
            break;
        }

        if (frameSleepMs > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(frameSleepMs));
        }
    }

    if (m_context && m_context->isDeviceLost()) {
        m_deviceLostShutdown = true;
    }

    if (m_deviceLostShutdown) {
        SPDLOG_ERROR("Application: Halted due to VK_ERROR_DEVICE_LOST — skipping post-loop GPU captures");
    } else {
        if (m_context && m_context->isInitialized()) {
            m_context->waitIdle();
        }

        if (m_renderer && m_context && m_renderedFrames > 0 && !m_context->isDeviceLost()) {
            if (!m_screenshotPath.empty()) {
                if (!m_renderer->saveScreenshotPNG(*m_context, m_screenshotPath)) {
                    SPDLOG_ERROR("Failed to save PNG screenshot to '{}'", m_screenshotPath.string());
                }
            }
            if (!m_screenshotUiPath.empty()) {
                if (!m_renderer->saveCompositeScreenshotPNG(*m_context, m_screenshotUiPath)) {
                    SPDLOG_ERROR("Failed to save composite UI PNG screenshot to '{}'", m_screenshotUiPath.string());
                }
            }
            if (!m_exrOutputPath.empty()) {
                if (!m_renderer->saveScreenshotEXR(*m_context, m_exrOutputPath)) {
                    SPDLOG_ERROR("Failed to save EXR capture to '{}'", m_exrOutputPath.string());
                }
            }
        }
    }

    logDiagnosticsSummary();
}

void Application::onVariantSelected(const std::string& primPath, const std::string& variantSet,
                                    const std::string& variantName) {
    if (m_scene && m_scene->setVariantSelection(primPath, variantSet, variantName)) {
        SPDLOG_INFO("Switched USD variant {}[{}] -> {}", primPath, variantSet, variantName);
        refreshSceneUIState();
    }
}

void Application::setupUICallbacks() {
    if (!m_imguiUI) {
        return;
    }

    m_imguiUI->setLoadFileCallback([this](const std::string& path) { loadScene(path); });

    m_imguiUI->setExitCallback([this]() {
        requestShutdown();
        if (m_window) {
            glfwSetWindowShouldClose(m_window, GLFW_TRUE);
        }
    });

    m_imguiUI->setPlayPauseCallback([this]() { togglePlayback(); });

    m_imguiUI->setStepFrameCallback([this](int delta) { stepFrames(delta); });

    m_imguiUI->setSeekFrameCallback([this](float frame) { seekFrame(frame); });

    m_imguiUI->setPlaybackSpeedCallback([this](float speed) { setPlaybackSpeed(speed); });

    m_imguiUI->setLoopCallback([this](bool loop) { setLoop(loop); });

    m_imguiUI->setWireframeCallback([this](bool wireframe) {
        if (m_renderer) {
            m_renderer->setWireframeMode(wireframe);
        }
    });

    m_imguiUI->setRenderModeCallback([this](RenderMode mode) {
        if (m_renderer) {
            m_renderer->setRenderMode(mode);
        }
    });

    m_imguiUI->setDebugViewCallback([this](DebugView view) {
        if (m_renderer) {
            m_renderer->setDebugView(view);
        }
    });

    m_imguiUI->setTonemapModeCallback([this](TonemapMode mode) {
        if (m_renderer) {
            m_renderer->setTonemapMode(mode);
        }
    });

    m_imguiUI->setGISettingsCallback([this](const LumenGISettings& settings) {
        if (m_renderer) {
            m_renderer->setGISettings(settings);
        }
    });

    m_imguiUI->setCameraSelectCallback([this](int idx) { selectSceneCamera(idx); });

    m_imguiUI->setVariantSelectCallback(
        [this](const std::string& primPath, const std::string& variantSet, const std::string& variantName) {
            onVariantSelected(primPath, variantSet, variantName);
        });

    m_imguiUI->setResetCameraCallback([this]() { resetCameraToSceneDefault(); });

    m_imguiUI->setPrimVisibilityCallback([this](const std::string& primPath, bool visible) {
        if (m_scene && m_scene->setPrimVisible(primPath, visible)) {
            refreshSceneUIState();
        }
    });

    m_imguiUI->setPrimSelectCallback([this](const std::string& primPath) { setSelectedPrimPath(primPath); });

    m_imguiUI->setSelectionSelectCallback([this](const SelectionItem& item, SelectionOp op) {
        resetDepthCycleState();
        CommandArgs args;
        args["items"] = std::vector<SelectionItem>{item};
        args["op"] = std::string(selectionOpToString(op));
        args["reveal"] = false; // Already clicked directly inside the Outliner
        (void)m_commandRegistry.invoke("selection.set", args, &m_commandHistory);
    });

    m_imguiUI->setClearSelectionCallback([this]() { clearSelection(); });

    m_imguiUI->setFrameSelectionCallback([this]() { frameSelection(); });

    m_imguiUI->setUndoCallback([this]() { (void)undo(); });

    m_imguiUI->setRedoCallback([this]() { (void)redo(); });

    m_imguiUI->setSelectionOutlineCallback([this](bool enabled) { setSelectionOutlineEnabled(enabled); });

    m_imguiUI->setFrameBoundsCallback([this](const Bounds& bounds) { frameBounds(bounds); });

    m_imguiUI->setGpuSkinningCallback([this](bool enabled) { setGpuSkinningEnabled(enabled); });

    m_imguiUI->setGpuCullingCallback([this](bool enabled) { setGpuCullingEnabled(enabled); });

    m_imguiUI->setMaterialXLiveShadersCallback([this](bool enabled) { setMaterialXLiveShadersEnabled(enabled); });

    m_imguiUI->setVolumetricsCallback([this](bool enabled) { setVolumetricsEnabled(enabled); });

    m_imguiUI->setUpscalerConfigCallback([this](const UpscalerConfig& cfg) { setUpscalerConfig(cfg); });

    m_imguiUI->setAsyncComputeCallback([this](bool enabled) { setAsyncComputeEnabled(enabled); });

    m_imguiUI->setMultithreadedRecordingCallback([this](bool enabled) { setMultithreadedRecording(enabled); });

    m_imguiUI->setShaderHotReloadCallback([this](bool enabled) { setShaderHotReloadEnabled(enabled); });

    m_imguiUI->setManualShaderReloadCallback([this]() {
        if (m_renderer && m_context) {
            m_renderer->pollShaderHotReload(*m_context, /*forceImmediate=*/true);
        }
    });

    m_imguiUI->setResetAccumulationCallback([this]() { resetPathTracerAccumulation(); });

    const auto uiStart = static_cast<float>(m_animPlayer.getStartTimeCode());
    const auto uiEnd = static_cast<float>(m_animPlayer.getEndTimeCode());
    m_imguiUI->setFrameRange(uiStart, std::max(uiEnd, uiStart + 1.0f));
}

void Application::syncCursorPositionFromWindow() {
    if (m_window) {
        glfwGetCursorPos(m_window, &m_lastMouseX, &m_lastMouseY);
        m_hasLastMousePos = true;
    }
}

void Application::updateActiveDragMode() {
    if (m_marqueeActive) {
        m_activeDragMode = ViewportDragMode::Marquee;
    } else if (m_altCameraChordActive) {
        if (m_mouseLeftPressed) {
            m_activeDragMode = ViewportDragMode::Tumble;
        } else if (m_mouseMiddlePressed) {
            m_activeDragMode = ViewportDragMode::Track;
        } else if (m_mouseRightPressed) {
            m_activeDragMode = ViewportDragMode::Dolly;
        } else {
            m_altCameraChordActive = false;
            m_activeDragMode = ViewportDragMode::None;
        }
    } else {
        m_activeDragMode = ViewportDragMode::None;
    }
}

void Application::cursorToNormalizedUV(double xpos, double ypos, float& outU, float& outV) const {
    int winW = 0;
    int winH = 0;
    if (m_window && !m_simulatedMinimized) {
        glfwGetWindowSize(m_window, &winW, &winH);
    }
    if (winW <= 0 || winH <= 0) {
        winW = std::max(1, m_windowWidth);
        winH = std::max(1, m_windowHeight);
    }
    outU = std::clamp(static_cast<float>(xpos / static_cast<double>(winW)), 0.0f, 1.0f);
    outV = std::clamp(static_cast<float>(ypos / static_cast<double>(winH)), 0.0f, 1.0f);
}

Application::PickAnchorState Application::capturePickAnchor(double x, double y) const {
    PickAnchorState state{};
    state.x = x;
    state.y = y;
    if (m_camera) {
        state.camPos = m_camera->getPosition();
        state.camTarget = m_camera->getTarget();
        state.vpW = m_camera->getViewportWidth();
        state.vpH = m_camera->getViewportHeight();
    }
    if (m_renderer) {
        state.fovY = m_renderer->getCameraFovY();
    }
    if (m_scene) {
        state.sceneRev = m_scene->getRevision();
        state.transformRev = m_scene->getTransformRevision();
    }
    return state;
}

bool Application::isSameDepthCycleAnchor(const PickAnchorState& a, const PickAnchorState& b) noexcept {
    const double pixelDist = std::hypot(a.x - b.x, a.y - b.y);
    if (pixelDist > kDepthCyclePixelRadius) {
        return false;
    }
    if (a.vpW != b.vpW || a.vpH != b.vpH || a.sceneRev != b.sceneRev || a.transformRev != b.transformRev) {
        return false;
    }
    if (glm::length(a.camPos - b.camPos) > 1e-4f || glm::length(a.camTarget - b.camTarget) > 1e-4f ||
        std::abs(a.fovY - b.fovY) > 1e-3f) {
        return false;
    }
    return true;
}

void Application::resetDepthCycleState() {
    m_hasLastPickAnchor = false;
    m_depthCycleExcludedInstances.clear();
}

void Application::cancelActiveMarquee() {
    m_lmbSelectPending = false;
    m_marqueeActive = false;
    m_mouseLeftPressed = false;
    updateActiveDragMode();
    if (m_imguiUI) {
        m_imguiUI->setMarqueeOverlay(MarqueeOverlayState{});
    }
}

void Application::submitViewportPointPick(double cursorX, double cursorY, SelectionOp op) {
    if (!m_renderer || !m_scene || !m_scene->isLoaded()) {
        return;
    }

    float normU = 0.5f;
    float normV = 0.5f;
    cursorToNormalizedUV(cursorX, cursorY, normU, normV);

    const PickAnchorState curAnchor = capturePickAnchor(cursorX, cursorY);
    const bool isDepthCycle = (op == SelectionOp::Replace) && m_hasLastPickAnchor &&
                              !m_depthCycleExcludedInstances.empty() &&
                              isSameDepthCycleAnchor(curAnchor, m_lastPickAnchor);

    GpuPickRequest req{};
    req.normU = normU;
    req.normV = normV;
    req.op = op;
    req.skipTransparentGlass = false;
    if (isDepthCycle) {
        req.forceRaycast = true;
        req.excludeSceneInstances = m_depthCycleExcludedInstances;
    } else {
        req.forceRaycast = false;
        if (op == SelectionOp::Replace) {
            resetDepthCycleState();
        }
    }
    req.userTag = ++m_nextPickTag;
    m_pendingPickContexts[req.userTag] =
        PendingPickContext{.anchor = curAnchor, .normU = normU, .normV = normV, .isDepthCycle = isDepthCycle};

    m_renderer->requestPointPick(req);
}

void Application::submitViewportMarqueePick(double x0, double y0, double x1, double y1, SelectionOp op) {
    if (!m_renderer || !m_scene || !m_scene->isLoaded()) {
        return;
    }

    resetDepthCycleState();

    float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
    cursorToNormalizedUV(x0, y0, u0, v0);
    cursorToNormalizedUV(x1, y1, u1, v1);

    GpuMarqueeRequest req{};
    req.normU0 = std::min(u0, u1);
    req.normV0 = std::min(v0, v1);
    req.normU1 = std::max(u0, u1);
    req.normV1 = std::max(v0, v1);
    req.op = op;
    req.userTag = ++m_nextPickTag;

    m_renderer->requestMarqueePick(req);
}

void Application::handleGpuPickResult(const GpuPickResult& result) {
    PendingPickContext pickCtx{};
    bool hasPickCtx = false;
    if (result.userTag != 0u) {
        if (auto it = m_pendingPickContexts.find(result.userTag); it != m_pendingPickContexts.end()) {
            pickCtx = it->second;
            hasPickCtx = true;
            m_pendingPickContexts.erase(it);
        }
    }

    if (!m_scene || !m_scene->isLoaded()) {
        resetDepthCycleState();
        return;
    }

    if (result.isMarquee) {
        resetDepthCycleState();
        std::vector<SelectionItem> items;
        items.reserve(result.marqueeSceneInstances.size());
        for (uint32_t instIdx : result.marqueeSceneInstances) {
            SelectionItem item = m_scene->selectionItemForInstance(instIdx);
            if (item.isValid()) {
                items.push_back(std::move(item));
            }
        }

        if (items.empty()) {
            if (result.op == SelectionOp::Replace) {
                (void)m_commandRegistry.invoke("selection.clear", {}, &m_commandHistory);
            }
            return;
        }

        CommandArgs args;
        args["items"] = std::move(items);
        args["op"] = std::string(selectionOpToString(result.op));
        args["reveal"] = true;
        (void)m_commandRegistry.invoke("selection.set", args, &m_commandHistory);
        return;
    }

    // Point pick result
    if (result.hit) {
        SelectionItem item = m_scene->selectionItemForInstance(result.sceneInstanceIndex);
        if (!item.isValid()) {
            if (result.op == SelectionOp::Replace) {
                resetDepthCycleState();
                (void)m_commandRegistry.invoke("selection.clear", {}, &m_commandHistory);
            }
            return;
        }

        CommandArgs args;
        args["items"] = std::vector<SelectionItem>{std::move(item)};
        args["op"] = std::string(selectionOpToString(result.op));
        args["reveal"] = true;
        (void)m_commandRegistry.invoke("selection.set", args, &m_commandHistory);

        if (result.op == SelectionOp::Replace && hasPickCtx) {
            m_hasLastPickAnchor = true;
            m_lastPickAnchor = pickCtx.anchor;
            if (!pickCtx.isDepthCycle) {
                m_depthCycleExcludedInstances.clear();
                m_depthCycleExcludedInstances.push_back(result.sceneInstanceIndex);
            } else if (std::find(m_depthCycleExcludedInstances.begin(), m_depthCycleExcludedInstances.end(),
                                 result.sceneInstanceIndex) == m_depthCycleExcludedInstances.end()) {
                m_depthCycleExcludedInstances.push_back(result.sceneInstanceIndex);
            }
        } else {
            resetDepthCycleState();
        }
        return;
    }

    // Point pick missed:
    // If this was a depth-layer cycle step and no deeper hit exists, wrap back to the front-most surface!
    if (hasPickCtx && pickCtx.isDepthCycle && !m_depthCycleExcludedInstances.empty()) {
        const uint32_t frontIdx = m_depthCycleExcludedInstances.front();
        const auto& instances = m_scene->getInstances();
        if (frontIdx < instances.size() && instances[frontIdx].visible) {
            SelectionItem frontItem = m_scene->selectionItemForInstance(frontIdx);
            if (frontItem.isValid()) {
                m_hasLastPickAnchor = true;
                m_lastPickAnchor = pickCtx.anchor;
                m_depthCycleExcludedInstances.assign(1u, frontIdx);

                CommandArgs args;
                args["items"] = std::vector<SelectionItem>{std::move(frontItem)};
                args["op"] = std::string("replace");
                args["reveal"] = true;
                (void)m_commandRegistry.invoke("selection.set", args, &m_commandHistory);
                return;
            }
        }
    }

    resetDepthCycleState();
    if (result.op == SelectionOp::Replace) {
        (void)m_commandRegistry.invoke("selection.clear", {}, &m_commandHistory);
    }
}

float Application::getViewportHeightForTrack() const {
    if (m_window && !m_simulatedMinimized) {
        int winW = 0;
        int winH = 0;
        glfwGetWindowSize(m_window, &winW, &winH);
        if (winH > 0) {
            return static_cast<float>(winH);
        }
    }
    return static_cast<float>(std::max(1, m_windowHeight));
}

void Application::handleMouseButton(int button, int action, int mods) {
    const bool isPress = (action == GLFW_PRESS);
    const bool isRelease = (action == GLFW_RELEASE);
    if (!isPress && !isRelease) {
        return;
    }

    if (isPress && !m_hasLastMousePos) {
        syncCursorPositionFromWindow();
    }

    const bool altHeld = (mods & GLFW_MOD_ALT) != 0;

    if (isPress) {
        if (altHeld || m_altCameraChordActive) {
            // Strict Maya/Houdini camera navigation (Alt+LMB Tumble, Alt+MMB Track, Alt+RMB Dolly)
            if (m_lmbSelectPending || m_marqueeActive) {
                cancelActiveMarquee();
            }
            m_altCameraChordActive = true;
            if (button == GLFW_MOUSE_BUTTON_LEFT) {
                m_mouseLeftPressed = true;
            } else if (button == GLFW_MOUSE_BUTTON_MIDDLE) {
                m_mouseMiddlePressed = true;
            } else if (button == GLFW_MOUSE_BUTTON_RIGHT) {
                m_mouseRightPressed = true;
            } else {
                return;
            }
            updateActiveDragMode();
            return;
        }

        // Without Alt: plain/Shift/Ctrl LMB initiates Pick or Marquee; plain MMB/RMB reserved (no camera move)
        if (button == GLFW_MOUSE_BUTTON_LEFT) {
            m_mouseLeftPressed = true;
            m_lmbSelectPending = true;
            m_marqueeActive = false;
            m_lmbPressX = m_lastMouseX;
            m_lmbPressY = m_lastMouseY;
            m_lmbCurrentX = m_lastMouseX;
            m_lmbCurrentY = m_lastMouseY;
            if ((mods & GLFW_MOD_CONTROL) != 0) {
                m_pendingSelectOp = SelectionOp::Toggle;
            } else if ((mods & GLFW_MOD_SHIFT) != 0) {
                m_pendingSelectOp = SelectionOp::Add;
            } else {
                m_pendingSelectOp = SelectionOp::Replace;
            }
            updateActiveDragMode();
        }
        return;
    }

    // Release
    if (button == GLFW_MOUSE_BUTTON_LEFT) {
        if (m_lmbSelectPending) {
            const bool wasMarquee = m_marqueeActive;
            const SelectionOp op = m_pendingSelectOp;
            const double x0 = m_lmbPressX;
            const double y0 = m_lmbPressY;
            const double x1 = m_lmbCurrentX;
            const double y1 = m_lmbCurrentY;

            m_mouseLeftPressed = false;
            m_lmbSelectPending = false;
            m_marqueeActive = false;
            updateActiveDragMode();
            if (m_imguiUI) {
                m_imguiUI->setMarqueeOverlay(MarqueeOverlayState{});
            }

            if (wasMarquee) {
                submitViewportMarqueePick(x0, y0, x1, y1, op);
            } else if (!(ImGui::GetCurrentContext() != nullptr && ImGui::IsAnyItemActive())) {
                submitViewportPointPick(x1, y1, op);
            }
            return;
        }
        m_mouseLeftPressed = false;
    } else if (button == GLFW_MOUSE_BUTTON_MIDDLE) {
        m_mouseMiddlePressed = false;
    } else if (button == GLFW_MOUSE_BUTTON_RIGHT) {
        m_mouseRightPressed = false;
    } else {
        return;
    }

    if (!m_mouseLeftPressed && !m_mouseMiddlePressed && !m_mouseRightPressed) {
        m_altCameraChordActive = false;
    }
    updateActiveDragMode();
}

void Application::handleMouseMotion(double xpos, double ypos) {
    if (!m_hasLastMousePos) {
        m_lastMouseX = xpos;
        m_lastMouseY = ypos;
        m_hasLastMousePos = true;
        return;
    }

    const double deltaX = xpos - m_lastMouseX;
    const double deltaY = ypos - m_lastMouseY;

    m_lastMouseX = xpos;
    m_lastMouseY = ypos;

    if (m_lmbSelectPending) {
        m_lmbCurrentX = xpos;
        m_lmbCurrentY = ypos;
        const double travelPx = std::hypot(xpos - m_lmbPressX, ypos - m_lmbPressY);
        if (!m_marqueeActive && travelPx > kMarqueeDragThresholdPx) {
            m_marqueeActive = true;
            updateActiveDragMode();
        }
        return;
    }

    if (!m_camera || m_activeDragMode == ViewportDragMode::None) {
        return;
    }

    const auto dx = static_cast<float>(deltaX);
    const auto dy = static_cast<float>(deltaY);

    switch (m_activeDragMode) {
    case ViewportDragMode::Tumble:
        if (m_cameraHasAuthoredUp && (dx != 0.0f || dy != 0.0f)) {
            m_camera->setUp(glm::vec3(0.0f, 1.0f, 0.0f));
            m_cameraHasAuthoredUp = false;
        }
        m_camera->tumble(dx, dy);
        break;
    case ViewportDragMode::Track: {
        const float fovY = m_renderer ? m_renderer->getCameraFovY() : 45.0f;
        m_camera->track(dx, dy, getViewportHeightForTrack(), fovY);
        break;
    }
    case ViewportDragMode::Dolly: m_camera->dolly(dx, dy); break;
    case ViewportDragMode::Marquee:
    case ViewportDragMode::None: break;
    }
}

void Application::handleMouseScroll(double yoffset) {
    if (!m_camera) {
        return;
    }

    m_camera->zoom(static_cast<float>(yoffset) * Camera::kDefaultScrollSensitivity);
}

void Application::handleCursorEnter(bool entered) {
    if (!entered && !isMouseDragging() && !m_lmbSelectPending) {
        m_hasLastMousePos = false;
    }
}

void Application::clearMouseDragState() {
    m_mouseLeftPressed = false;
    m_mouseMiddlePressed = false;
    m_mouseRightPressed = false;
    m_altCameraChordActive = false;
    m_lmbSelectPending = false;
    m_marqueeActive = false;
    m_activeDragMode = ViewportDragMode::None;
    m_hasLastMousePos = false;
    if (m_imguiUI) {
        m_imguiUI->setMarqueeOverlay(MarqueeOverlayState{});
    }
}

void Application::simulateMouseButton(int button, int action, int mods) {
    // Match real GLFW callback chaining order (ImGui_ImplGlfw_MouseButtonCallback invokes
    // PrevUserCallbackMousebutton before io.AddMouseButtonEvent).
    const bool blockedByImGui = (action == GLFW_PRESS && imguiBlocksViewportMousePress());
    if (!blockedByImGui) {
        handleMouseButton(button, action, mods);
    }

    if (ImGui::GetCurrentContext() != nullptr) {
        ImGuiIO& io = ImGui::GetIO();
        injectImGuiModifiers(io, mods);
        if (button >= 0 && button < ImGuiMouseButton_COUNT) {
            io.AddMouseButtonEvent(button, action == GLFW_PRESS);
        }
    }
}

void Application::simulateCursorPos(double xpos, double ypos) {
    if (m_imguiContext && m_imguiContext->isInitialized()) {
        m_imguiContext->setSimulatedMousePos(static_cast<float>(xpos), static_cast<float>(ypos));
    } else if (ImGui::GetCurrentContext() != nullptr) {
        ImGui::GetIO().AddMousePosEvent(static_cast<float>(xpos), static_cast<float>(ypos));
    }

    handleMouseMotion(xpos, ypos);
}

void Application::simulateScroll(double xoffset, double yoffset) {
    if (!imguiWantsMouse()) {
        handleMouseScroll(yoffset);
    }

    if (ImGui::GetCurrentContext() != nullptr) {
        ImGui::GetIO().AddMouseWheelEvent(static_cast<float>(xoffset), static_cast<float>(yoffset));
    }
}

void Application::simulateScroll(double yoffset) {
    simulateScroll(0.0, yoffset);
}

void Application::simulateKey(int key, int action, int mods, int scancode) {
    // Match real GLFW callback chaining order: Application::handleKey runs before ImGui IO enqueue.
    handleKey(key, scancode, action, mods);

    if (ImGui::GetCurrentContext() != nullptr) {
        ImGuiIO& io = ImGui::GetIO();
        injectImGuiModifiers(io, mods);
        const ImGuiKey igKey = glfwKeyToImGuiKey(key);
        if (igKey != ImGuiKey_None && (action == GLFW_PRESS || action == GLFW_RELEASE || action == GLFW_REPEAT)) {
            io.AddKeyEvent(igKey, action != GLFW_RELEASE);
        }
    }
}

void Application::simulateChar(uint32_t codepoint) {
    if (m_imguiContext && m_imguiContext->isInitialized()) {
        m_imguiContext->simulateChar(codepoint);
    } else if (ImGui::GetCurrentContext() != nullptr && codepoint != 0u) {
        ImGui::GetIO().AddInputCharacter(codepoint);
    }
}

void Application::simulateTextInput(std::string_view utf8) {
    if (m_imguiContext && m_imguiContext->isInitialized()) {
        m_imguiContext->simulateTextInput(utf8);
    } else if (ImGui::GetCurrentContext() != nullptr && !utf8.empty()) {
        const std::string nullTerminated(utf8);
        ImGui::GetIO().AddInputCharactersUTF8(nullTerminated.c_str());
    }
}

void Application::simulateWindowFocus(bool focused) {
    if (!focused) {
        clearMouseDragState();
    }
    if (ImGui::GetCurrentContext() != nullptr) {
        ImGui::GetIO().AddFocusEvent(focused);
    }
}

void Application::simulateCursorEnter(bool entered) {
    handleCursorEnter(entered);
    if (!entered) {
        if (m_imguiContext && m_imguiContext->isInitialized()) {
            m_imguiContext->clearSimulatedMousePos();
        }
        if (ImGui::GetCurrentContext() != nullptr) {
            ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        }
    }
}

void Application::simulateFramebufferResize(uint32_t width, uint32_t height) {
    if (width == 0u || height == 0u) {
        handleFramebufferResize(0u, 0u);
        return;
    }

    m_simulatedMinimized = false;
    if (m_window) {
        glfwSetWindowSize(m_window, static_cast<int>(width), static_cast<int>(height));
        for (int attempt = 0; attempt < 30; ++attempt) {
            glfwPollEvents();
            int fbW = 0;
            int fbH = 0;
            glfwGetFramebufferSize(m_window, &fbW, &fbH);
            if (std::cmp_equal(fbW, width) && std::cmp_equal(fbH, height)) {
                break;
            }
            glfwWaitEventsTimeout(0.01);
        }
        int fbW = 0;
        int fbH = 0;
        glfwGetFramebufferSize(m_window, &fbW, &fbH);
        if (fbW > 0 && fbH > 0) {
            handleFramebufferResize(static_cast<uint32_t>(fbW), static_cast<uint32_t>(fbH));
            return;
        }
    }

    handleFramebufferResize(width, height);
}

} // namespace usd_vk
