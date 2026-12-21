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
#include "usd/stage.hpp"

#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usd/variantSets.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <vector>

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

    if (m_context && m_context->isInitialized()) {
        m_context->waitIdle();
    }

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

    m_context = std::make_unique<VulkanContext>();
    if (!m_context->initialize(m_window, enableValidationLayers)) {
        SPDLOG_ERROR("Failed to initialize Vulkan context");
        shutdown();
        return false;
    }

    m_renderer = std::make_unique<Renderer>();
    m_renderer->setGISettings(m_initialGISettings);
    if (!m_renderer->initialize(*m_context)) {
        SPDLOG_ERROR("Failed to initialize renderer");
        shutdown();
        return false;
    }

    m_scene = std::make_unique<Scene>();
    m_camera = std::make_unique<Camera>();
    m_renderer->setCamera(m_camera.get());

    m_imguiContext = std::make_unique<usd_vk::ImGuiContext>();
    if (!m_imguiContext->initialize(m_window, !headless)) {
        SPDLOG_ERROR("Failed to initialize ImGui context");
        shutdown();
        return false;
    }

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

    m_imguiUI = std::make_unique<usd_vk::ImGuiUI>();
    m_imguiUI->setRayTracingSupported(m_context->supportsRayTracing());
    m_imguiUI->setGISettings(m_renderer->getGISettings());
    setupUICallbacks();

    g_application = this;
    m_initialized = true;
    m_running.store(true, std::memory_order_relaxed);

    SPDLOG_INFO("Application initialized: {}x{} (validation={}, headless={}, RT={})",
                width, height,
                enableValidationLayers ? "on" : "off",
                headless ? "on" : "off",
                m_renderer->isRayTracingActive() ? "active" : "fallback");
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

    // Synchronize animation frame range & FPS with loaded USD stage
    const double fps = m_scene->getFps();
    m_framesPerSecond = (fps > 0.0) ? fps : 24.0;

    const double startTC = m_scene->getStartTimeCode();
    const double endTC = m_scene->getEndTimeCode();
    if (endTC > startTC) {
        m_startFrame = static_cast<float>(startTC);
        m_endFrame = static_cast<float>(endTC);
        m_currentFrame = std::clamp(m_currentFrame, m_startFrame, m_endFrame);
    } else {
        m_startFrame = 0.0f;
        m_endFrame = 0.0f;
        m_currentFrame = 0.0f;
    }

    if (m_imguiUI) {
        m_imguiUI->setFrameRange(m_startFrame, std::max(m_endFrame, m_startFrame + 1.0f));
        m_imguiUI->setCurrentFile(filePath);
    }

    if (m_renderer) {
        m_renderer->setScene(m_scene.get());
    }

    // Auto-select authored UsdGeomCamera (or frame scene bounds as fallback)
    if (!m_scene->getCameras().empty()) {
        const int camIdx = (m_requestedCameraIndex >= 0 &&
                            m_requestedCameraIndex < static_cast<int>(m_scene->getCameras().size()))
                               ? m_requestedCameraIndex
                               : 0;
        selectSceneCamera(camIdx);
    } else {
        m_activeCameraIndex = -1;
        const glm::vec3 bMin = m_scene->getMinBounds();
        const glm::vec3 bMax = m_scene->getMaxBounds();
        const float boundRadius = glm::length(bMax - bMin) * 0.5f;
        if (m_camera) {
            m_camera->frameBounds(bMin, bMax, 45.0f);
        }
        if (m_renderer) {
            const float nearClip = std::clamp(boundRadius * 0.01f, 0.0001f, 0.05f);
            const float farClip  = std::max(boundRadius * 100.0f, 500.0f);
            m_renderer->setCameraLens(45.0f, nearClip, farClip);
        }
    }

    refreshSceneUIState();
    return true;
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

    // Compute comfortable orbit pivot along camera forward axis
    const glm::vec3 sceneCenter = 0.5f * (m_scene->getMinBounds() + m_scene->getMaxBounds());
    float focusDist = glm::dot(sceneCenter - cam.position, cam.forward);
    if (focusDist < 0.5f) {
        focusDist = std::max(glm::length(sceneCenter - cam.position), 2.0f);
    }
    focusDist = std::clamp(focusDist, 0.5f, 100.0f);

    // Exact order required so Camera::setPosition computes spherical coords around target
    m_camera->setUp(cam.up);
    m_camera->setTarget(cam.position + cam.forward * focusDist);
    m_camera->setPosition(cam.position);

    // Authored USD cameras often specify focalLength + horizontalAperture without verticalAperture;
    // max(fovY, fovX) preserves intended wide framing across 16:9 viewports.
    const float fovY = std::clamp(std::max(cam.fovYDegrees, cam.fovXDegrees), 15.0f, 120.0f);
    if (m_renderer) {
        m_renderer->setCameraLens(fovY, std::max(cam.nearClip, 0.01f), std::max(cam.farClip, 100.0f));
        m_renderer->resetTemporalHistory();
    }

    m_activeCameraIndex = clamped;
    SPDLOG_INFO("Selected USD camera [{}] '{}' (pos=({:.2f},{:.2f},{:.2f}), fovY={:.1f} deg)",
                clamped, cam.name, cam.position.x, cam.position.y, cam.position.z, fovY);
    refreshSceneUIState();
    return true;
}

void Application::resetCameraToSceneDefault() {
    if (m_scene && !m_scene->getCameras().empty()) {
        selectSceneCamera(m_activeCameraIndex >= 0 ? m_activeCameraIndex : 0);
    } else if (m_scene && m_scene->isLoaded() && m_camera) {
        const glm::vec3 bMin = m_scene->getMinBounds();
        const glm::vec3 bMax = m_scene->getMaxBounds();
        const float boundRadius = glm::length(bMax - bMin) * 0.5f;
        m_camera->frameBounds(bMin, bMax, 45.0f);
        if (m_renderer) {
            const float nearClip = std::clamp(boundRadius * 0.01f, 0.0001f, 0.05f);
            const float farClip  = std::max(boundRadius * 100.0f, 500.0f);
            m_renderer->setCameraLens(45.0f, nearClip, farClip);
            m_renderer->resetTemporalHistory();
        }
    } else if (m_camera) {
        m_camera->reset();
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

    // Discover USD VariantSets on the loaded stage
    std::vector<usd_vk::VariantSetUIInfo> variantSets;
    if (const USDStage* stage = m_scene->getStage(); stage && stage->isValid()) {
        if (pxr::UsdStageRefPtr raw = stage->getRawStage()) {
            for (const pxr::UsdPrim& prim : raw->Traverse()) {
                if (!prim.HasVariantSets()) {
                    continue;
                }
                const std::string primPath = prim.GetPath().GetString();
                for (const std::string& setName : stage->getVariantSetNames(primPath)) {
                    usd_vk::VariantSetUIInfo info{};
                    info.primPath = primPath;
                    info.variantSetName = setName;
                    info.variants = stage->getVariantNames(primPath, setName);
                    info.currentSelection = stage->getVariantSelection(primPath, setName);
                    if (!info.variants.empty()) {
                        variantSets.push_back(std::move(info));
                    }
                }
            }
        }
    }
    m_imguiUI->setVariantSets(variantSets);
}

void Application::setRenderMode(usd_vk::RenderMode mode) {
    m_initialGISettings.renderMode = mode;
    if (m_renderer) {
        m_renderer->setRenderMode(mode);
    }
    if (m_imguiUI) {
        m_imguiUI->setRenderMode(mode);
    }
}

void Application::setDebugView(usd_vk::DebugView view) {
    m_initialGISettings.debugView = view;
    if (m_renderer) {
        m_renderer->setDebugView(view);
    }
    if (m_imguiUI) {
        m_imguiUI->setDebugView(view);
    }
}

void Application::setTonemapMode(usd_vk::TonemapMode mode) {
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
    m_initialGISettings.exposure = std::clamp(exposure, 0.05f, 16.0f);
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

void Application::setRequestedCameraIndex(int index) {
    m_requestedCameraIndex = std::max(0, index);
    if (m_scene && m_scene->isLoaded() && !m_scene->getCameras().empty()) {
        selectSceneCamera(m_requestedCameraIndex);
    }
}

void Application::run() {
    if (!m_initialized) {
        SPDLOG_ERROR("Application not initialized");
        return;
    }

    mainLoop();
}

double Application::getCurrentTime() const {
    return (m_framesPerSecond > 0.0)
               ? (static_cast<double>(m_currentFrame) / m_framesPerSecond)
               : 0.0;
}

void Application::setPlaybackSpeed(float speed) {
    m_playbackSpeed = std::clamp(speed, 0.0f, 10.0f);
}

void Application::togglePlayback() {
    m_playing = !m_playing;
    SPDLOG_INFO("Animation {}", m_playing ? "playing" : "paused");
}

void Application::seekFrame(float frame) {
    m_currentFrame = std::clamp(frame, m_startFrame, std::max(m_startFrame, m_endFrame));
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
    if (enabled) {
        m_initialGISettings.renderMode = usd_vk::RenderMode::Wireframe;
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

        if (m_playing) {
            const float frameSpan = std::max(0.0f, m_endFrame - m_startFrame);
            if (frameSpan > 0.0f) {
                m_currentFrame += m_deltaTime * static_cast<float>(m_framesPerSecond) * m_playbackSpeed;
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
        if (m_scene && m_scene->isLoaded() && m_endFrame > m_startFrame) {
            m_scene->updateAnimation(animTime);
        }

        if (m_imguiUI) {
            m_imguiUI->setPlaying(m_playing);
            m_imguiUI->setCurrentFrame(m_currentFrame);
            m_imguiUI->setPlaybackSpeed(m_playbackSpeed);
            m_imguiUI->setLoop(m_loop);
            if (m_renderer) {
                m_imguiUI->setGISettings(m_renderer->getGISettings());
                m_imguiUI->setGIStats(m_renderer->getGIStats());
            }
        }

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

    // Export headless / CLI screenshots from pre-ImGui HDR buffer
    if (m_renderer && m_context && m_renderedFrames > 0) {
        if (!m_screenshotPath.empty()) {
            if (!m_renderer->saveScreenshotPNG(*m_context, m_screenshotPath)) {
                SPDLOG_ERROR("Failed to save PNG screenshot to '{}'", m_screenshotPath.string());
            }
        }
        if (!m_exrOutputPath.empty()) {
            if (!m_renderer->saveScreenshotEXR(*m_context, m_exrOutputPath)) {
                SPDLOG_ERROR("Failed to save EXR capture to '{}'", m_exrOutputPath.string());
            }
        }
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
        }
    });

    m_imguiUI->setRenderModeCallback([this](usd_vk::RenderMode mode) {
        if (m_renderer) {
            m_renderer->setRenderMode(mode);
        }
    });

    m_imguiUI->setDebugViewCallback([this](usd_vk::DebugView view) {
        if (m_renderer) {
            m_renderer->setDebugView(view);
        }
    });

    m_imguiUI->setTonemapModeCallback([this](usd_vk::TonemapMode mode) {
        if (m_renderer) {
            m_renderer->setTonemapMode(mode);
        }
    });

    m_imguiUI->setGISettingsCallback([this](const usd_vk::LumenGISettings& settings) {
        if (m_renderer) {
            m_renderer->setGISettings(settings);
        }
    });

    m_imguiUI->setCameraSelectCallback([this](int idx) {
        selectSceneCamera(idx);
    });

    m_imguiUI->setVariantSelectCallback(
        [this](const std::string& primPath, const std::string& variantSet, const std::string& variantName) {
            if (m_scene && m_scene->setVariantSelection(primPath, variantSet, variantName)) {
                SPDLOG_INFO("Switched USD variant {}[{}] -> {}", primPath, variantSet, variantName);
                refreshSceneUIState();
            }
        }
    );

    m_imguiUI->setResetCameraCallback([this]() {
        resetCameraToSceneDefault();
    });

    m_imguiUI->setFrameRange(m_startFrame, std::max(m_endFrame, m_startFrame + 1.0f));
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
