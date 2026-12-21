#include "camera.hpp"

#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cmath>

namespace usd_vk {

namespace {

constexpr float maxElevationRadians() {
    return glm::radians(Camera::kMaxElevationDegrees);
}

} // namespace

Camera::Camera() {
    updatePosition();
}

glm::mat4 Camera::getViewMatrix() const {
    return glm::lookAt(m_position, m_target, m_up);
}

glm::mat4 Camera::getProjectionMatrix(float aspect, float fov,
                                      float nearPlane, float farPlane) const {
    const float safeAspect = (aspect > 1e-4f) ? aspect : 1.0f;
    const float safeNear = std::max(nearPlane, 1e-4f);
    const float safeFar = std::max(farPlane, safeNear + 0.1f);

    // Explicitly produce Vulkan right-handed [0, 1] depth clip space matching GLM_FORCE_DEPTH_ZERO_TO_ONE
    glm::mat4 proj = glm::perspectiveRH_ZO(glm::radians(fov), safeAspect, safeNear, safeFar);
    // Flip Y for Vulkan clip space (+Y points downward in framebuffer coordinates)
    proj[1][1] *= -1.0f;
    return proj;
}

glm::mat4 Camera::getProjectionMatrix() const {
    return getProjectionMatrix(m_aspectRatio, 45.0f, 0.1f, 1000.0f);
}

void Camera::setAspectRatio(float aspect) {
    if (std::isfinite(aspect) && aspect > 1e-4f) {
        m_aspectRatio = aspect;
    }
}

void Camera::setViewportSize(uint32_t width, uint32_t height) {
    if (width > 0u && height > 0u) {
        m_viewportWidth = width;
        m_viewportHeight = height;
        m_aspectRatio = static_cast<float>(width) / static_cast<float>(height);
    }
}

void Camera::setPosition(const glm::vec3& pos) {
    m_position = pos;
    const glm::vec3 offset = m_position - m_target;
    const float len = glm::length(offset);
    if (len > 1e-6f) {
        const float maxElev = maxElevationRadians();
        m_radius = std::clamp(len, kMinRadius, kMaxRadius);
        m_azimuth = std::atan2(offset.x, offset.z);
        m_elevation = std::clamp(
            std::asin(std::clamp(offset.y / len, -1.0f, 1.0f)),
            -maxElev,
            maxElev
        );
    }
}

void Camera::setTarget(const glm::vec3& target) {
    m_target = target;
    updatePosition();
}

void Camera::setUp(const glm::vec3& up) {
    const float len = glm::length(up);
    if (len > 1e-6f) {
        m_up = up / len;
    }
}

void Camera::setFromPose(const glm::vec3& position,
                         const glm::vec3& target,
                         const glm::vec3& up) {
    setUp(up);
    m_target = target;

    const glm::vec3 offset = position - target;
    const float len = glm::length(offset);
    if (len > 1e-6f) {
        const float maxElev = maxElevationRadians();
        m_radius = std::clamp(len, kMinRadius, kMaxRadius);
        m_azimuth = std::atan2(offset.x, offset.z);
        m_elevation = std::clamp(
            std::asin(std::clamp(offset.y / len, -1.0f, 1.0f)),
            -maxElev,
            maxElev
        );
    }
    updatePosition();
}

void Camera::setRadius(float radius) {
    m_radius = std::clamp(radius, kMinRadius, kMaxRadius);
    updatePosition();
}

void Camera::setAzimuth(float azimuth) {
    m_azimuth = azimuth;
    updatePosition();
}

void Camera::setElevation(float elevation) {
    // Clamp elevation strictly to [-89.5 deg, +89.5 deg] to prevent gimbal lock at poles
    const float maxElev = maxElevationRadians();
    m_elevation = std::clamp(elevation, -maxElev, maxElev);
    updatePosition();
}

void Camera::reset() {
    m_target = glm::vec3(0.0f);
    m_up = glm::vec3(0.0f, 1.0f, 0.0f);
    m_radius = 3.5f;
    m_azimuth = glm::radians(45.0f);
    m_elevation = glm::radians(30.0f);
    updatePosition();
}

void Camera::frameBounds(const glm::vec3& minBounds, const glm::vec3& maxBounds, float fov) {
    const glm::vec3 extent = maxBounds - minBounds;
    const float boundRadius = glm::length(extent) * 0.5f;
    m_target = (minBounds + maxBounds) * 0.5f;
    m_up = glm::vec3(0.0f, 1.0f, 0.0f);
    if (boundRadius > 1e-6f) {
        const float halfFovRad = glm::radians(std::clamp(fov, 10.0f, 150.0f)) * 0.5f;
        const float dist = (boundRadius / std::sin(halfFovRad)) * 1.25f;
        m_radius = std::clamp(dist, kMinRadius, kMaxRadius);
    }
    updatePosition();
}

void Camera::orbit(float deltaAzimuth, float deltaElevation) {
    m_azimuth += deltaAzimuth;
    setElevation(m_elevation + deltaElevation);
}

void Camera::tumble(float deltaPixelsX, float deltaPixelsY, float sensitivity) {
    // Exact Maya viewport tumble convention (GLFW screen coords: +X right, +Y down):
    //   dx > 0 -> object front rotates RIGHT -> camera orbits LEFT (azimuth decreases)
    //   dy > 0 -> object front tilts DOWN    -> camera rises UP   (elevation increases)
    orbit(-deltaPixelsX * sensitivity, +deltaPixelsY * sensitivity);
}

void Camera::zoom(float delta) {
    // Exponential zoom stays strictly positive and symmetric under rapid drag/scroll input
    const float factor = std::exp(-delta);
    setRadius(m_radius * factor);
}

void Camera::dolly(float deltaPixelsX, float deltaPixelsY, float sensitivity) {
    // Exact Maya Alt+RMB dolly convention:
    //   dragging RIGHT (dx > 0) or DOWN (dy > 0) dollies IN (decreases radius)
    //   dragging LEFT  (dx < 0) or UP   (dy < 0) dollies OUT (increases radius)
    const float combinedDelta = (deltaPixelsX + deltaPixelsY) * sensitivity;
    zoom(combinedDelta);
}

void Camera::track(float deltaPixelsX, float deltaPixelsY,
                   float viewportHeight, float fovYDegrees) {
    // Exact Maya 1:1 screen-space track at the target plane:
    //   worldUnitsPerPixel = 2 * radius * tan(fovY / 2) / max(viewportHeight, 1)
    //   dx > 0 -> rendered object shifts RIGHT -> camera & target move LEFT (-right)
    //   dy > 0 -> rendered object shifts DOWN  -> camera & target move UP   (+cameraUp)
    const float safeHeight = std::max(viewportHeight, 1.0f);
    const float clampedFov = std::clamp(fovYDegrees, 5.0f, 165.0f);
    const float worldUnitsPerPixel =
        (2.0f * m_radius * std::tan(glm::radians(clampedFov) * 0.5f)) / safeHeight;

    const glm::vec3 camRight = right();
    const glm::vec3 camUp = cameraUp();

    m_target -= camRight * (deltaPixelsX * worldUnitsPerPixel);
    m_target += camUp * (deltaPixelsY * worldUnitsPerPixel);
    updatePosition();
}

void Camera::pan(float deltaX, float deltaY, float viewportHeight, float fovYDegrees) {
    const float effectiveHeight = (viewportHeight > 0.0f)
                                      ? viewportHeight
                                      : static_cast<float>(std::max(1u, m_viewportHeight));
    track(deltaX, deltaY, effectiveHeight, fovYDegrees);
}

void Camera::updatePosition() {
    // Convert spherical coordinates to Cartesian position around target (+Y up)
    const float cosElev = std::cos(m_elevation);
    m_position.x = m_target.x + m_radius * std::sin(m_azimuth) * cosElev;
    m_position.y = m_target.y + m_radius * std::sin(m_elevation);
    m_position.z = m_target.z + m_radius * std::cos(m_azimuth) * cosElev;
}

glm::vec3 Camera::forward() const {
    const glm::vec3 dir = m_target - m_position;
    const float len = glm::length(dir);
    if (len > 1e-6f) {
        return dir / len;
    }
    return glm::vec3(0.0f, 0.0f, -1.0f);
}

glm::vec3 Camera::right() const {
    const glm::vec3 r = glm::cross(forward(), m_up);
    const float len = glm::length(r);
    if (len > 1e-6f) {
        return r / len;
    }
    return glm::vec3(1.0f, 0.0f, 0.0f);
}

glm::vec3 Camera::cameraUp() const {
    const glm::vec3 u = glm::cross(right(), forward());
    const float len = glm::length(u);
    if (len > 1e-6f) {
        return u / len;
    }
    return m_up;
}

} // namespace usd_vk
