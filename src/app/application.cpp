#include "application.hpp"

#include "camera/camera.hpp"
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
#include <cmath>

namespace {

Application* getAppFromWindow(GLFWwindow* window) {
    if (window) {
        if (auto* app = static_cast<Application*>(glfwGetWindowUserPointer(window))) {
            return app;
        }
    }
    return g_application;
}

bool imguiWantsKeyboard() {
    return ImGui::GetCurrentContext() != nullptr && ImGui::GetIO().WantCaptureKeyboard;
}

bool imguiWantsTextInput() {
    return ImGui::GetCurrentContext() != nullptr && ImGui::GetIO().WantTextInput;
}

bool imguiWantsMouse() {
    return ImGui::GetCurrentContext() != nullptr && ImGui::GetIO().WantCaptureMouse;
}

void framebufferResizeCallback(GLFWwindow* window, int width, int height) {
    if (auto* app = getAppFromWindow(window)) {
        app->handleFramebufferResize(
            static_cast<uint32_t>(std::max(width, 0)),
            static_cast<uint32_t>(std::max(height, 0))
        );
    }
}

void keyCallback(GLFWwindow* window, int key, int /*scancode*/, int action, int mods) {
    auto* app = getAppFromWindow(window);
    if (!app) {
        return;
    }

    // Handle Ctrl+O globally unless typing into an ImGui text field
    if (action == GLFW_PRESS && key == GLFW_KEY_O && (mods & GLFW_MOD_CONTROL) != 0) {
        if (!imguiWantsTextInput()) {
            app->openFileDialog();
        }
        return;
    }

    if (imguiWantsKeyboard()) {
        return;
    }

    if (action == GLFW_PRESS || action == GLFW_REPEAT) {
        switch (key) {
            case GLFW_KEY_ESCAPE:
                if (action == GLFW_PRESS) {
                    app->requestShutdown();
                    glfwSetWindowShouldClose(window, GLFW_TRUE);
                }
                break;
            case GLFW_KEY_SPACE:
                if (action == GLFW_PRESS) {
                    app->togglePlayback();
                }
                break;
            case GLFW_KEY_LEFT:
                app->previousFrame();
                break;
            case GLFW_KEY_RIGHT:
                app->nextFrame();
                break;
            default:
                break;
        }
    }
}

void cursorPosCallback(GLFWwindow* window, double xpos, double ypos) {
    auto* app = getAppFromWindow(window);
    if (!app) {
        return;
    }

    // Allow active viewport drags to continue smoothly, and keep cursor tracking synced
    // so re-entering the viewport from an ImGui window never causes a jump.
    if (imguiWantsMouse() && !app->isMouseDragging()) {
        app->handleMouseMotion(xpos, ypos);
        return;
    }

    app->handleMouseMotion(xpos, ypos);
}

void scrollCallback(GLFWwindow* window, double /*xoffset*/, double yoffset) {
    auto* app = getAppFromWindow(window);
    if (!app || imguiWantsMouse()) {
        return;
    }

    app->handleMouseScroll(yoffset);
}

void mouseButtonCallback(GLFWwindow* window, int button, int action, int mods) {
    auto* app = getAppFromWindow(window);
    if (!app) {
        return;
    }

    // Always process mouse button releases even if cursor is over ImGui,
    // preventing stuck drag state when releasing over a UI panel.
    if (action == GLFW_PRESS && imguiWantsMouse()) {
        return;
    }

    app->handleMouseButton(button, action, mods);
}

void windowFocusCallback(GLFWwindow* window, int focused) {
    if (focused == GLFW_FALSE) {
        if (auto* app = getAppFromWindow(window)) {
            app->clearMouseDragState();
        }
    }
}

} // namespace

std::atomic<bool> Application::s_globalShutdownRequested{false};
Application* g_application = nullptr;

Application::Application() = default;

Application::~Application() {
    shutdown();
}

void Application::shutdown() {
    m_running.store(false, std::memory_order_relaxed);

    // 1. Wait for all GPU work to complete before destroying any Vulkan objects
    if (m_context && m_context->isInitialized()) {
        m_context->waitIdle();
    }

    // 2. Detach UI and tear down ImGui Vulkan backend before ImGui context and VulkanContext
    m_imguiUI.reset();

    if (m_renderer) {
        m_renderer->setImGuiRenderer(nullptr);
    }

    if (m_imguiRenderer) {
        m_imguiRenderer->shutdown();
        m_imguiRenderer.reset();
    }

    if (m_imguiContext) {
        m_imguiContext->shutdown();
        m_imguiContext.reset();
    }

    // 3. Clean up Renderer GPU resources while VulkanContext/Device is still alive
    if (m_renderer) {
        if (m_context && m_context->isInitialized()) {
            m_renderer->cleanup(*m_context);
        }
        m_renderer.reset();
    }

    // 4. Release scene and camera
    m_scene.reset();
    m_camera.reset();

    // 5. Destroy VulkanContext (Swapchain, Device, Surface, Instance) BEFORE destroying GLFWwindow!
    if (m_context) {
        m_context->shutdown();
        m_context.reset();
    }

    // 6. Destroy GLFW window and terminate GLFW last (WSI spec requirement)
    destroyWindow();

    m_initialized = false;
    if (g_application == this) {
        g_application = nullptr;
    }
}

bool Application::initialize(const std::string& windowTitle,
                             int width,
                             int height,
                             bool enableValidationLayers,
                             bool headless) {
    if (m_initialized) {
        SPDLOG_ERROR("Application already initialized");
        return false;
    }

    m_windowWidth = width;
    m_windowHeight = height;
    m_headless = headless;

    if (!createWindow(windowTitle, width, height, headless)) {
        shutdown();
        return false;
    }

    // Initialize Vulkan context
    m_context = std::make_unique<VulkanContext>();
    if (!m_context->initialize(m_window, enableValidationLayers)) {
        SPDLOG_ERROR("Failed to initialize Vulkan context");
        shutdown();
        return false;
    }

    // Initialize renderer
    m_renderer = std::make_unique<Renderer>();
    if (!m_renderer->initialize(*m_context)) {
        SPDLOG_ERROR("Failed to initialize renderer");
        shutdown();
        return false;
    }

    // Initialize scene and camera
    m_scene = std::make_unique<Scene>();
    m_camera = std::make_unique<Camera>();
    m_renderer->setCamera(m_camera.get());

    // Initialize ImGui context (GLFW platform backend; disable imgui.ini writes in headless mode)
    m_imguiContext = std::make_unique<usd_vk::ImGuiContext>();
    if (!m_imguiContext->initialize(m_window, !headless)) {
        SPDLOG_ERROR("Failed to initialize ImGui context");
        shutdown();
        return false;
    }

    // Initialize ImGui Vulkan renderer against swapchain's compatible render pass
    const VulkanSwapchain& swapchain = m_context->getSwapchain();
    const uint32_t imageCount = swapchain.getImageCount();
    const uint32_t minImageCount = std::max(swapchain.getMinImageCount(), 2u);

    m_imguiRenderer = std::make_unique<usd_vk::ImGuiRenderer>();
    if (!m_imguiRenderer->initialize(*m_context,
                                     swapchain.getRenderPass(),
                                     minImageCount,
                                     imageCount,
                                     0)) {
        SPDLOG_ERROR("Failed to initialize ImGui renderer");
        shutdown();
        return false;
    }

    m_renderer->setImGuiRenderer(m_imguiRenderer.get());

    // Initialize ImGui UI
    m_imguiUI = std::make_unique<usd_vk::ImGuiUI>();
    m_imguiUI->setRayTracingSupported(m_context->supportsRayTracing());
    setupUICallbacks();

    g_application = this;
    m_initialized = true;
    m_running.store(true, std::memory_order_relaxed);

    SPDLOG_INFO("Application initialized: {}x{} (validation={}, headless={}, RT={})",
                width, height,
                enableValidationLayers ? "on" : "off",
                headless ? "on" : "off",
                m_context->supportsRayTracing() ? "yes" : "no");
    return true;
}

bool Application::loadScene(const std::string& filePath) {
    if (!m_scene) {
        SPDLOG_ERROR("Scene not initialized");
        return false;
    }

    SPDLOG_INFO("Loading scene: {}", filePath);
    if (!m_scene->load(filePath)) {
        SPDLOG_ERROR("Failed to load scene: {}", filePath);
        return false;
    }

    // Synchronize animation frame range with loaded scene
    const double startTC = m_scene->getStartTimeCode();
    const double endTC = m_scene->getEndTimeCode();
    if (endTC > startTC) {
        if (startTC == 0.0 && (endTC - startTC) < 10.0) {
            // Stub Scene reports endTimeCode in seconds (100/24); convert to frames
            m_startFrame = 0.0f;
            m_endFrame = std::max(1.0f, static_cast<float>(std::round(endTC * m_framesPerSecond)));
        } else {
            m_startFrame = static_cast<float>(startTC);
            m_endFrame = static_cast<float>(endTC);
        }
        m_currentFrame = std::clamp(m_currentFrame, m_startFrame, m_endFrame);
        if (m_imguiUI) {
            m_imguiUI->setFrameRange(m_startFrame, m_endFrame);
        }
    }

    if (m_renderer) {
        m_renderer->setScene(m_scene.get());
    }

    if (m_imguiUI) {
        m_imguiUI->setCurrentFile(filePath);
    }

    return true;
}

void Application::run() {
    if (!m_initialized) {
        SPDLOG_ERROR("Application not initialized");
        return;
    }

    mainLoop();
}

double Application::getCurrentTime() const {
    return static_cast<double>(m_currentFrame) / m_framesPerSecond;
}

void Application::setPlaybackSpeed(float speed) {
    m_playbackSpeed = std::clamp(speed, 0.0f, 10.0f);
}

void Application::togglePlayback() {
    m_playing = !m_playing;
    SPDLOG_INFO("Animation {}", m_playing ? "playing" : "paused");
}

void Application::seekFrame(float frame) {
    m_currentFrame = std::clamp(frame, m_startFrame, m_endFrame);
    m_playing = false;
}

void Application::stepFrames(int delta) {
    seekFrame(m_currentFrame + static_cast<float>(delta));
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
    if (m_renderer) {
        m_renderer->notifyFramebufferResized(width, height);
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
    glfwSetKeyCallback(m_window, keyCallback);
    glfwSetCursorPosCallback(m_window, cursorPosCallback);
    glfwSetScrollCallback(m_window, scrollCallback);
    glfwSetMouseButtonCallback(m_window, mouseButtonCallback);
    glfwSetWindowFocusCallback(m_window, windowFocusCallback);

    SPDLOG_INFO("Window created: {}x{} (headless={})", width, height, headless ? "true" : "false");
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

void Application::mainLoop() {
    m_lastFrameTime = static_cast<float>(glfwGetTime());
    m_renderedFrames = 0;

    while (m_running.load(std::memory_order_relaxed) &&
           !s_globalShutdownRequested.load(std::memory_order_relaxed) &&
           m_window != nullptr &&
           !glfwWindowShouldClose(m_window)) {
        glfwPollEvents();
        handleInput();

        if (!m_running.load(std::memory_order_relaxed) ||
            s_globalShutdownRequested.load(std::memory_order_relaxed) ||
            glfwWindowShouldClose(m_window)) {
            break;
        }

        // Pause rendering cleanly while window is minimized (0x0 framebuffer)
        int fbWidth = 0;
        int fbHeight = 0;
        glfwGetFramebufferSize(m_window, &fbWidth, &fbHeight);
        if (fbWidth == 0 || fbHeight == 0) {
            glfwWaitEventsTimeout(0.05);
            m_lastFrameTime = static_cast<float>(glfwGetTime());
            continue;
        }

        const float now = static_cast<float>(glfwGetTime());
        m_deltaTime = std::clamp(now - m_lastFrameTime, 0.0f, 0.25f);
        m_lastFrameTime = now;
        m_elapsedTime += m_deltaTime;

        // Single coherent playback clock driven by m_currentFrame
        if (m_playing) {
            const float frameSpan = std::max(0.0f, m_endFrame - m_startFrame);
            m_currentFrame += m_deltaTime * static_cast<float>(m_framesPerSecond) * m_playbackSpeed;
            if (frameSpan > 0.0f) {
                if (m_currentFrame > m_endFrame) {
                    if (m_loop) {
                        m_currentFrame = m_startFrame + std::fmod(m_currentFrame - m_startFrame, frameSpan);
                    } else {
                        m_currentFrame = m_endFrame;
                        m_playing = false;
                    }
                } else if (m_currentFrame < m_startFrame) {
                    if (m_loop) {
                        m_currentFrame = m_endFrame - std::fmod(m_startFrame - m_currentFrame, frameSpan);
                    } else {
                        m_currentFrame = m_startFrame;
                        m_playing = false;
                    }
                }
            } else {
                m_currentFrame = m_startFrame;
            }
        }

        const double animTime = getCurrentTime();
        if (m_scene && m_scene->isLoaded()) {
            m_scene->updateAnimation(animTime);
        }

        // Sync application state into UI
        if (m_imguiUI) {
            m_imguiUI->setPlaying(m_playing);
            m_imguiUI->setCurrentFrame(m_currentFrame);
            m_imguiUI->setPlaybackSpeed(m_playbackSpeed);
            m_imguiUI->setLoop(m_loop);
            if (m_renderer) {
                m_imguiUI->setWireframeMode(m_renderer->isWireframeMode());
            }
        }

        // Exact Dear ImGui + Vulkan frame order:
        // ImGuiRenderer::newFrame -> ImGuiContext::newFrame -> UI::render -> ImGui::Render -> Renderer::render
        if (m_imguiRenderer) {
            m_imguiRenderer->newFrame();
        }
        if (m_imguiContext) {
            m_imguiContext->newFrame();
        }
        if (m_imguiUI) {
            m_imguiUI->render();
        }
        if (m_imguiContext) {
            m_imguiContext->render();
        }

        if (m_renderer && m_context) {
            m_renderer->render(*m_context, static_cast<float>(animTime));
        }

        ++m_renderedFrames;
        if (m_maxFrames > 0 && m_renderedFrames >= m_maxFrames) {
            break;
        }
    }

    if (m_context && m_context->isInitialized()) {
        m_context->waitIdle();
    }
}

void Application::handleInput() {
    // Reserved for continuous per-frame input polling
}

void Application::setupUICallbacks() {
    if (!m_imguiUI) {
        return;
    }

    m_imguiUI->setLoadFileCallback([this](const std::string& path) {
        loadScene(path);
    });

    m_imguiUI->setExitCallback([this]() {
        requestShutdown();
        if (m_window) {
            glfwSetWindowShouldClose(m_window, GLFW_TRUE);
        }
    });

    m_imguiUI->setPlayPauseCallback([this]() {
        togglePlayback();
    });

    m_imguiUI->setStepFrameCallback([this](int delta) {
        stepFrames(delta);
    });

    m_imguiUI->setSeekFrameCallback([this](float frame) {
        seekFrame(frame);
    });

    m_imguiUI->setPlaybackSpeedCallback([this](float speed) {
        setPlaybackSpeed(speed);
    });

    m_imguiUI->setLoopCallback([this](bool loop) {
        setLoop(loop);
    });

    m_imguiUI->setWireframeCallback([this](bool wireframe) {
        if (m_renderer) {
            m_renderer->setWireframeMode(wireframe);
            SPDLOG_INFO("Wireframe mode: {}", wireframe ? "enabled" : "disabled");
        }
    });

    m_imguiUI->setResetCameraCallback([this]() {
        if (m_camera) {
            m_camera->reset();
        }
    });

    m_imguiUI->setFrameRange(m_startFrame, m_endFrame);
}

void Application::handleMouseButton(int button, int action, int /*mods*/) {
    if (button == GLFW_MOUSE_BUTTON_LEFT) {
        if (action == GLFW_PRESS) {
            m_mouseLeftPressed = true;
            if (m_window) {
                glfwGetCursorPos(m_window, &m_lastMouseX, &m_lastMouseY);
                m_hasLastMousePos = true;
            }
        } else if (action == GLFW_RELEASE) {
            m_mouseLeftPressed = false;
        }
    } else if (button == GLFW_MOUSE_BUTTON_RIGHT) {
        if (action == GLFW_PRESS) {
            m_mouseRightPressed = true;
            if (m_window) {
                glfwGetCursorPos(m_window, &m_lastMouseX, &m_lastMouseY);
                m_hasLastMousePos = true;
            }
        } else if (action == GLFW_RELEASE) {
            m_mouseRightPressed = false;
        }
    }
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

    if (!m_camera) {
        return;
    }

    if (m_mouseLeftPressed) {
        constexpr float orbitSpeed = 0.005f;
        m_camera->orbit(
            static_cast<float>(-deltaX) * orbitSpeed,
            static_cast<float>(-deltaY) * orbitSpeed
        );
    }

    if (m_mouseRightPressed) {
        m_camera->pan(
            static_cast<float>(deltaX),
            static_cast<float>(deltaY)
        );
    }
}

void Application::handleMouseScroll(double yoffset) {
    if (!m_camera) {
        return;
    }

    constexpr float zoomSpeed = 0.12f;
    m_camera->zoom(static_cast<float>(yoffset) * zoomSpeed);
}

void Application::clearMouseDragState() {
    m_mouseLeftPressed = false;
    m_mouseRightPressed = false;
    m_hasLastMousePos = false;
}
