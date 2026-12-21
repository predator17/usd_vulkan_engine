#include "camera.hpp"

#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cmath>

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

void Camera::setPosition(const glm::vec3& pos) {
    m_position = pos;
    const glm::vec3 offset = m_position - m_target;
    const float len = glm::length(offset);
    if (len > 1e-6f) {
        m_radius = std::clamp(len, kMinRadius, kMaxRadius);
        m_azimuth = std::atan2(offset.x, offset.z);
        m_elevation = std::clamp(
            std::asin(std::clamp(offset.y / len, -1.0f, 1.0f)),
            -glm::half_pi<float>() + 0.01f,
            glm::half_pi<float>() - 0.01f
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

void Camera::setRadius(float radius) {
    m_radius = std::clamp(radius, kMinRadius, kMaxRadius);
    updatePosition();
}

void Camera::setAzimuth(float azimuth) {
    m_azimuth = azimuth;
    updatePosition();
}

void Camera::setElevation(float elevation) {
    // Clamp elevation to avoid gimbal lock at poles
    m_elevation = std::clamp(
        elevation,
        -glm::half_pi<float>() + 0.01f,
        glm::half_pi<float>() - 0.01f
    );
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

void Camera::zoom(float delta) {
    // Exponential zoom stays strictly positive and symmetric under rapid scroll input
    const float factor = std::exp(-delta);
    setRadius(m_radius * factor);
}

void Camera::pan(float deltaX, float deltaY) {
    // Pan in camera screen space using camera-basis right and up vectors
    const glm::vec3 camRight = right();
    const glm::vec3 camUp = cameraUp();

    const float panScale = m_radius * 0.002f;
    m_target += camRight * (-deltaX * panScale);
    m_target += camUp * (deltaY * panScale);
    updatePosition();
}

void Camera::updatePosition() {
    // Convert spherical coordinates to Cartesian position around target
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
