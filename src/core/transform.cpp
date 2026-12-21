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

void Transform::setPosition(const glm::vec3& pos) {
    m_position = pos;
    markDirty();
}

void Transform::setRotation(const glm::quat& rot) {
    const float len = glm::length(rot);
    m_rotation = (len > 1e-6f) ? (rot / len) : glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
    markDirty();
}

void Transform::setScale(const glm::vec3& s) {
    m_scale = s;
    markDirty();
}

void Transform::setScale(float s) {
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
    if (m_dirty) {
        if (m_parent) {
            m_worldMatrix = m_parent->getWorldMatrix() * getLocalMatrix();
        } else {
            m_worldMatrix = getLocalMatrix();
        }
        m_dirty = false;
    }
    return m_worldMatrix;
}

void Transform::translate(const glm::vec3& delta) {
    m_position += delta;
    markDirty();
}

void Transform::rotate(const glm::quat& delta) {
    const float len = glm::length(delta);
    if (len <= 1e-6f) {
        return;
    }
    m_rotation = glm::normalize(m_rotation * (delta / len));
    markDirty();
}

void Transform::rotate(float angle, const glm::vec3& axis) {
    const float axisLen = glm::length(axis);
    if (axisLen <= 1e-6f) {
        return;
    }
    m_rotation = glm::normalize(m_rotation * glm::angleAxis(angle, axis / axisLen));
    markDirty();
}

void Transform::scale(const glm::vec3& factor) {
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

void Transform::markDirty() {
    m_dirty = true;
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
