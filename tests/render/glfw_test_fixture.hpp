#pragma once

#include <GLFW/glfw3.h>
#include <catch2/catch_all.hpp>
#include <render/vulkan_context.hpp>
#include <string>
#include <utility>

namespace usd_vk::test {

/**
 * @brief Process-lifetime singleton managing glfwInit() / glfwTerminate().
 *
 * Ensures GLFW is initialized once per test binary and terminated only at
 * process exit, preventing cross-TU ODR bugs and premature glfwTerminate()
 * desynchronization regardless of Catch2 test execution order.
 */
class GlfwProcessGuard {
public:
    static GlfwProcessGuard& instance() {
        static GlfwProcessGuard guard;
        return guard;
    }

    bool isAvailable() const { return m_initialized && m_vulkanSupported; }
    bool isGlfwInitialized() const { return m_initialized; }

    GlfwProcessGuard(const GlfwProcessGuard&) = delete;
    GlfwProcessGuard& operator=(const GlfwProcessGuard&) = delete;

private:
    GlfwProcessGuard() {
        m_initialized = (glfwInit() == GLFW_TRUE);
        if (m_initialized) {
            m_vulkanSupported = (glfwVulkanSupported() == GLFW_TRUE);
        }
    }

    ~GlfwProcessGuard() {
        if (m_initialized) {
            glfwTerminate();
            m_initialized = false;
        }
    }

    bool m_initialized = false;
    bool m_vulkanSupported = false;
};

/**
 * @brief RAII wrapper for an invisible GLFW window used by Vulkan render tests.
 */
class ScopedGlfwWindow {
public:
    ScopedGlfwWindow(int width = 800, int height = 600, const char* title = "usd_vk_test") {
        if (!GlfwProcessGuard::instance().isAvailable()) {
            return;
        }
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
        m_window = glfwCreateWindow(width, height, title, nullptr, nullptr);
    }

    ~ScopedGlfwWindow() {
        if (m_window) {
            glfwDestroyWindow(m_window);
            m_window = nullptr;
        }
    }

    ScopedGlfwWindow(const ScopedGlfwWindow&) = delete;
    ScopedGlfwWindow& operator=(const ScopedGlfwWindow&) = delete;

    ScopedGlfwWindow(ScopedGlfwWindow&& other) noexcept : m_window(std::exchange(other.m_window, nullptr)) {}

    ScopedGlfwWindow& operator=(ScopedGlfwWindow&& other) noexcept {
        if (this != &other) {
            if (m_window) {
                glfwDestroyWindow(m_window);
            }
            m_window = std::exchange(other.m_window, nullptr);
        }
        return *this;
    }

    GLFWwindow* get() const { return m_window; }
    bool valid() const { return m_window != nullptr; }
    bool hasDisplay() const { return valid(); }
    explicit operator bool() const { return valid(); }

private:
    GLFWwindow* m_window = nullptr;
};

/**
 * @brief RAII fixture owning a hidden GLFW window and VulkanContext in strict WSI teardown order.
 *
 * Member order guarantees VulkanContext::shutdown() (vkDestroySurfaceKHR) always runs
 * BEFORE glfwDestroyWindow(), even when a Catch2 assertion fails.
 */
struct ScopedVulkanTestContext {
    ScopedGlfwWindow window;
    VulkanContext context;

    explicit ScopedVulkanTestContext(int width = 800, int height = 600, bool enableValidation = true,
                                     const char* title = "usd_vk_test")
        : window(width, height, title) {
        if (window.valid()) {
            static_cast<void>(context.initialize(window.get(), enableValidation));
        }
    }

    ~ScopedVulkanTestContext() {
        if (context.isInitialized()) {
            context.shutdown();
        }
    }

    ScopedVulkanTestContext(const ScopedVulkanTestContext&) = delete;
    ScopedVulkanTestContext& operator=(const ScopedVulkanTestContext&) = delete;

    bool hasDisplay() const { return window.valid(); }
    bool ready() const { return window.valid() && context.isInitialized(); }
};

} // namespace usd_vk::test

#define SKIP_IF_NO_DISPLAY(fixture)                                                                                    \
    do {                                                                                                               \
        if (!(fixture).hasDisplay()) {                                                                                 \
            SKIP("No display/GLFW Vulkan surface available in headless environment");                                  \
        }                                                                                                              \
    } while (0)
