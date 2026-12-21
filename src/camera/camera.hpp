#pragma once

#include <glm/glm.hpp>

/**
 * @brief Camera with orbit controls for viewport interaction
 *
 * Uses spherical coordinates (radius, azimuth, elevation) around a target point
 * and produces Vulkan-ready projection matrices (depth [0, 1] + Y-flip).
 */
class Camera {
public:
    Camera();

    // Position control
    void setPosition(const glm::vec3& pos);
    void setTarget(const glm::vec3& target);
    void setUp(const glm::vec3& up);

    // Orbit control parameters
    void setRadius(float radius);
    void setAzimuth(float azimuth);
    void setElevation(float elevation);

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

    // Matrix generation (projection includes Vulkan [0, 1] depth and Y-flip)
    glm::mat4 getViewMatrix() const;
    glm::mat4 getProjectionMatrix(float aspect, float fov = 45.0f,
                                  float nearPlane = 0.1f, float farPlane = 1000.0f) const;

    // Orbit controls (called from mouse input)
    void orbit(float deltaAzimuth, float deltaElevation);
    void zoom(float delta);
    void pan(float deltaX, float deltaY);

private:
    static constexpr float kMinRadius = 0.0005f;
    static constexpr float kMaxRadius = 5000.0f;

    void updatePosition();
    glm::vec3 forward() const;
    glm::vec3 right() const;
    glm::vec3 cameraUp() const;

    // Spherical coordinates (default position synchronized in constructor)
    float m_radius = 3.5f;
    float m_azimuth = glm::radians(45.0f);   // Horizontal angle
    float m_elevation = glm::radians(30.0f); // Vertical angle

    glm::vec3 m_position{0.0f, 0.0f, 0.0f};
    glm::vec3 m_target{0.0f, 0.0f, 0.0f};
    glm::vec3 m_up{0.0f, 1.0f, 0.0f};
};
