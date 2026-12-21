#pragma once

#include <glm/glm.hpp>

#include <cstdint>

namespace usd_vk {

/**
 * @brief Camera with Autodesk Maya-standard viewport navigation controls.
 *
 * Uses spherical coordinates (radius, azimuth, elevation) around a target point
 * with world +Y up, gimbal-safe elevation clamping ([-89.5 deg, +89.5 deg]),
 * exact Maya 1:1 screen-space tracking, smooth exponential dollying, and
 * Vulkan-ready projection matrices (depth [0, 1] + Y-flip).
 */
class Camera {
public:
    static constexpr float kMinRadius                = 0.0005f;
    static constexpr float kMaxRadius                = 5000.0f;
    static constexpr float kMaxElevationDegrees      = 89.5f;
    static constexpr float kDefaultTumbleSensitivity = 0.005f;
    static constexpr float kDefaultDollySensitivity  = 0.004f;
    static constexpr float kDefaultScrollSensitivity = 0.12f;

    Camera();

    // Position & orientation control
    void setPosition(const glm::vec3& pos);
    void setTarget(const glm::vec3& target);
    void setUp(const glm::vec3& up);
    void setFromPose(const glm::vec3& position,
                     const glm::vec3& target,
                     const glm::vec3& up = glm::vec3(0.0f, 1.0f, 0.0f));

    // Spherical orbit parameters
    void setRadius(float radius);
    void setAzimuth(float azimuth);
    void setElevation(float elevation);

    // Viewport & aspect ratio tracking
    void setAspectRatio(float aspect);
    void setViewportSize(uint32_t width, uint32_t height);
    float getAspectRatio() const { return m_aspectRatio; }
    uint32_t getViewportWidth() const { return m_viewportWidth; }
    uint32_t getViewportHeight() const { return m_viewportHeight; }

    // Framing and reset helpers
    void reset();
    void frameBounds(const glm::vec3& minBounds, const glm::vec3& maxBounds, float fov = 45.0f);

    // Getters
    glm::vec3 getPosition() const { return m_position; }
    glm::vec3 getTarget() const { return m_target; }
    glm::vec3 getUp() const { return m_up; }
    float getRadius() const { return m_radius; }
    float getAzimuth() const { return m_azimuth; }
    float getElevation() const { return m_elevation; }

    // Orthonormal camera basis vectors in world space
    glm::vec3 getForward() const { return forward(); }
    glm::vec3 getRight() const { return right(); }
    glm::vec3 getCameraUp() const { return cameraUp(); }

    // Matrix generation (projection includes Vulkan [0, 1] depth and Y-flip)
    glm::mat4 getViewMatrix() const;
    glm::mat4 getProjectionMatrix(float aspect, float fov = 45.0f,
                                  float nearPlane = 0.1f, float farPlane = 1000.0f) const;
    glm::mat4 getProjectionMatrix() const;

    // Low-level spherical & exponential primitives
    void orbit(float deltaAzimuth, float deltaElevation);
    void zoom(float delta);

    // Exact Autodesk Maya viewport controls (pixel deltas in GLFW screen coordinates: +X right, +Y down)
    // - Tumble: dx > 0 rotates front of object RIGHT (azimuth decreases);
    //           dy > 0 tilts front of object DOWN (elevation increases).
    void tumble(float deltaPixelsX, float deltaPixelsY,
                float sensitivity = kDefaultTumbleSensitivity);

    // - Track / Pan: exact 1:1 screen-space drag at target depth:
    //   dx > 0 shifts rendered object RIGHT (camera & target shift LEFT);
    //   dy > 0 shifts rendered object DOWN (camera & target shift UP).
    void track(float deltaPixelsX, float deltaPixelsY,
               float viewportHeight, float fovYDegrees = 45.0f);

    // Convenience alias using tracked viewport height when viewportHeight <= 0
    void pan(float deltaX, float deltaY,
             float viewportHeight = 0.0f, float fovYDegrees = 45.0f);

    // - Dolly: dragging RIGHT (dx > 0) or DOWN (dy > 0) dollies IN (radius decreases exponentially);
    //          dragging LEFT or UP dollies OUT (radius increases exponentially).
    void dolly(float deltaPixelsX, float deltaPixelsY,
               float sensitivity = kDefaultDollySensitivity);

private:
    void updatePosition();
    glm::vec3 forward() const;
    glm::vec3 right() const;
    glm::vec3 cameraUp() const;

    // Spherical coordinates (default position synchronized in constructor)
    float m_radius = 3.5f;
    float m_azimuth = glm::radians(45.0f);   // Horizontal angle around +Y
    float m_elevation = glm::radians(30.0f); // Vertical angle from XZ plane

    glm::vec3 m_position{0.0f, 0.0f, 0.0f};
    glm::vec3 m_target{0.0f, 0.0f, 0.0f};
    glm::vec3 m_up{0.0f, 1.0f, 0.0f};

    uint32_t m_viewportWidth = 1280u;
    uint32_t m_viewportHeight = 720u;
    float m_aspectRatio = 1280.0f / 720.0f;
};

} // namespace usd_vk
