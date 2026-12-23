#pragma once

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <vector>

namespace usd_vk {

/**
 * @brief Hierarchical 3D transform node with lazy cached world matrix.
 *
 * Threading model (Pixar OpenUSD / Unreal Engine single-threaded scene-graph ownership):
 * All mutations (`setPosition`, `setParent`, `markDirty`, etc.) and dirty cache
 * evaluations (`update()`, lazy `getWorldMatrix()` while dirty) must execute on the
 * owning scene thread. Once `update()` has populated a clean cache (`!isDirty()`),
 * concurrent read-only `getWorldMatrix()` calls across worker threads are race-free.
 */
class Transform {
public:
    Transform() = default;
    ~Transform();

    Transform(const Transform& other);
    Transform& operator=(const Transform& other);
    Transform(Transform&& other) noexcept;
    Transform& operator=(Transform&& other) noexcept;

    void setPosition(const glm::vec3& pos);
    void setRotation(const glm::quat& rot);
    void setScale(const glm::vec3& s);
    void setScale(float s);

    [[nodiscard]] glm::vec3 getPosition() const noexcept { return m_position; }
    [[nodiscard]] glm::quat getRotation() const noexcept { return m_rotation; }
    [[nodiscard]] glm::vec3 getScale() const noexcept { return m_scale; }

    [[nodiscard]] glm::mat4 getLocalMatrix() const;
    [[nodiscard]] glm::mat4 getWorldMatrix() const;

    void translate(const glm::vec3& delta);
    void rotate(const glm::quat& delta);
    void rotate(float angle, const glm::vec3& axis);
    void scale(const glm::vec3& factor);

    [[nodiscard]] glm::vec3 forward() const;
    [[nodiscard]] glm::vec3 up() const;
    [[nodiscard]] glm::vec3 right() const;

    void setParent(Transform* parent);
    [[nodiscard]] Transform* getParent() const noexcept { return m_parent; }
    [[nodiscard]] const std::vector<Transform*>& getChildren() const noexcept { return m_children; }
    void addChild(Transform* child);
    void removeChild(Transform* child);

    [[nodiscard]] bool isDirty() const noexcept { return m_dirty; }
    void markDirty() noexcept;
    void update();

private:
    bool isAncestorOf(const Transform* node) const noexcept;
    void detachAllChildren() noexcept;
    void attachChildInternal(Transform* child);
    void detachChildInternal(Transform* child) noexcept;
    void replaceChildInternal(Transform* oldChild, Transform* newChild) noexcept;

    glm::vec3 m_position{0.0f};
    glm::quat m_rotation{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec3 m_scale{1.0f};

    Transform* m_parent = nullptr;
    std::vector<Transform*> m_children;

    mutable bool m_dirty = true;
    mutable glm::mat4 m_worldMatrix{1.0f};
};

} // namespace usd_vk
