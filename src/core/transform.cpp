#include "transform.hpp"

#include <algorithm>
#include <cmath>

namespace usd_vk {

Transform::~Transform() {
    if (m_parent) {
        m_parent->detachChildInternal(this);
        m_parent = nullptr;
    }
    detachAllChildren();
}

Transform::Transform(const Transform& other)
    : m_position(other.m_position),
      m_rotation(other.m_rotation),
      m_scale(other.m_scale),
      m_parent(nullptr),
      m_dirty(true),
      m_worldMatrix(1.0f) {}

Transform& Transform::operator=(const Transform& other) {
    if (this != &other) {
        m_position = other.m_position;
        m_rotation = other.m_rotation;
        m_scale = other.m_scale;
        markDirty();
    }
    return *this;
}

Transform::Transform(Transform&& other) noexcept
    : m_position(other.m_position),
      m_rotation(other.m_rotation),
      m_scale(other.m_scale),
      m_parent(nullptr),
      m_dirty(true),
      m_worldMatrix(1.0f) {
    Transform* oldParent = other.m_parent;
    if (oldParent) {
        oldParent->detachChildInternal(&other);
        other.m_parent = nullptr;
        m_parent = oldParent;
        m_parent->attachChildInternal(this);
    }

    m_children = std::move(other.m_children);
    other.m_children.clear();
    for (auto* child : m_children) {
        if (child) {
            child->m_parent = this;
        }
    }
    markDirty();
}

Transform& Transform::operator=(Transform&& other) noexcept {
    if (this != &other) {
        if (m_parent) {
            m_parent->detachChildInternal(this);
            m_parent = nullptr;
        }
        detachAllChildren();

        m_position = other.m_position;
        m_rotation = other.m_rotation;
        m_scale = other.m_scale;

        Transform* oldParent = other.m_parent;
        if (oldParent) {
            oldParent->detachChildInternal(&other);
            other.m_parent = nullptr;
            m_parent = oldParent;
            m_parent->attachChildInternal(this);
        }

        m_children = std::move(other.m_children);
        other.m_children.clear();
        for (auto* child : m_children) {
            if (child) {
                child->m_parent = this;
            }
        }
        markDirty();
    }
    return *this;
}

namespace {

inline bool isFiniteVec3(const glm::vec3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

inline bool isFiniteQuat(const glm::quat& q) {
    return std::isfinite(q.w) && std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z);
}

} // namespace

void Transform::setPosition(const glm::vec3& pos) {
    if (!isFiniteVec3(pos)) {
        return;
    }
    m_position = pos;
    markDirty();
}

void Transform::setRotation(const glm::quat& rot) {
    if (!isFiniteQuat(rot)) {
        m_rotation = glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
        markDirty();
        return;
    }
    const float len = glm::length(rot);
    m_rotation = (std::isfinite(len) && len > 1e-6f)
                     ? (rot / len)
                     : glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
    markDirty();
}

void Transform::setScale(const glm::vec3& s) {
    if (!isFiniteVec3(s)) {
        return;
    }
    m_scale = s;
    markDirty();
}

void Transform::setScale(float s) {
    if (!std::isfinite(s)) {
        return;
    }
    m_scale = glm::vec3(s);
    markDirty();
}

glm::mat4 Transform::getLocalMatrix() const {
    glm::mat4 m(1.0f);
    m = glm::translate(m, m_position);
    m = m * glm::mat4_cast(m_rotation);
    m = glm::scale(m, m_scale);
    return m;
}

glm::mat4 Transform::getWorldMatrix() const {
    {
        std::scoped_lock lock(m_cacheMutex);
        if (!m_dirty) {
            return m_worldMatrix;
        }
    }

    // Compute parent world matrix outside child's mutex to prevent hierarchical lock inversion
    const glm::mat4 computed = m_parent
                                   ? (m_parent->getWorldMatrix() * getLocalMatrix())
                                   : getLocalMatrix();

    std::scoped_lock lock(m_cacheMutex);
    m_worldMatrix = computed;
    m_dirty = false;
    return m_worldMatrix;
}

void Transform::translate(const glm::vec3& delta) {
    if (!isFiniteVec3(delta)) {
        return;
    }
    m_position += delta;
    markDirty();
}

void Transform::rotate(const glm::quat& delta) {
    if (!isFiniteQuat(delta)) {
        return;
    }
    const float len = glm::length(delta);
    if (!std::isfinite(len) || len <= 1e-6f) {
        return;
    }
    const glm::quat next = m_rotation * (delta / len);
    const float nextLen = glm::length(next);
    if (std::isfinite(nextLen) && nextLen > 1e-6f) {
        m_rotation = next / nextLen;
        markDirty();
    }
}

void Transform::rotate(float angle, const glm::vec3& axis) {
    if (!std::isfinite(angle) || !isFiniteVec3(axis)) {
        return;
    }
    const float axisLen = glm::length(axis);
    if (!std::isfinite(axisLen) || axisLen <= 1e-6f) {
        return;
    }
    const glm::quat next = m_rotation * glm::angleAxis(angle, axis / axisLen);
    const float nextLen = glm::length(next);
    if (std::isfinite(nextLen) && nextLen > 1e-6f) {
        m_rotation = next / nextLen;
        markDirty();
    }
}

void Transform::scale(const glm::vec3& factor) {
    if (!isFiniteVec3(factor)) {
        return;
    }
    m_scale *= factor;
    markDirty();
}

glm::vec3 Transform::forward() const {
    return m_rotation * glm::vec3(0.0f, 0.0f, -1.0f);
}

glm::vec3 Transform::up() const {
    return m_rotation * glm::vec3(0.0f, 1.0f, 0.0f);
}

glm::vec3 Transform::right() const {
    return m_rotation * glm::vec3(1.0f, 0.0f, 0.0f);
}

void Transform::setParent(Transform* parent) {
    if (parent == this || parent == m_parent) {
        return;
    }
    // Reject cyclic hierarchy: `this` cannot become a child of any of its descendants
    if (parent != nullptr && isAncestorOf(parent)) {
        return;
    }

    if (m_parent) {
        m_parent->detachChildInternal(this);
    }

    m_parent = parent;
    if (m_parent) {
        m_parent->attachChildInternal(this);
    }
    markDirty();
}

void Transform::addChild(Transform* child) {
    if (!child || child == this) {
        return;
    }
    // Reject cycle if child is already an ancestor of this
    if (child->isAncestorOf(this)) {
        return;
    }
    if (child->m_parent == this) {
        attachChildInternal(child);
        return;
    }
    child->setParent(this);
}

void Transform::removeChild(Transform* child) {
    if (!child) {
        return;
    }
    const auto it = std::find(m_children.begin(), m_children.end(), child);
    if (it != m_children.end()) {
        m_children.erase(it);
        if (child->m_parent == this) {
            child->m_parent = nullptr;
            child->markDirty();
        }
    }
}

bool Transform::isDirty() const {
    std::scoped_lock lock(m_cacheMutex);
    return m_dirty;
}

void Transform::markDirty() {
    {
        std::scoped_lock lock(m_cacheMutex);
        m_dirty = true;
    }
    for (auto* child : m_children) {
        if (child) {
            child->markDirty();
        }
    }
}

void Transform::update() {
    (void)getWorldMatrix();
}

bool Transform::isAncestorOf(const Transform* node) const {
    const Transform* cur = node;
    while (cur != nullptr) {
        if (cur == this) {
            return true;
        }
        cur = cur->m_parent;
    }
    return false;
}

void Transform::detachAllChildren() {
    for (auto* child : m_children) {
        if (child) {
            child->m_parent = nullptr;
            child->markDirty();
        }
    }
    m_children.clear();
}

void Transform::attachChildInternal(Transform* child) {
    if (!child || child == this) {
        return;
    }
    if (std::find(m_children.begin(), m_children.end(), child) == m_children.end()) {
        m_children.push_back(child);
    }
}

void Transform::detachChildInternal(Transform* child) {
    const auto it = std::find(m_children.begin(), m_children.end(), child);
    if (it != m_children.end()) {
        m_children.erase(it);
    }
}

} // namespace usd_vk
