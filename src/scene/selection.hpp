#pragma once

#include <glm/glm.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace usd_vk {

/**
 * @brief Set-algebra operation applied to a SelectionSet.
 */
enum class SelectionOp : uint8_t {
    Replace = 0,
    Add = 1,
    Toggle = 2,
    Remove = 3
};

[[nodiscard]] constexpr std::string_view selectionOpToString(SelectionOp op) noexcept {
    switch (op) {
        case SelectionOp::Replace: return "replace";
        case SelectionOp::Add: return "add";
        case SelectionOp::Toggle: return "toggle";
        case SelectionOp::Remove: return "remove";
    }
    return "replace";
}

[[nodiscard]] constexpr std::optional<SelectionOp> selectionOpFromString(std::string_view str) noexcept {
    if (str == "replace" || str == "Replace") {
        return SelectionOp::Replace;
    }
    if (str == "add" || str == "Add") {
        return SelectionOp::Add;
    }
    if (str == "toggle" || str == "Toggle") {
        return SelectionOp::Toggle;
    }
    if (str == "remove" || str == "Remove") {
        return SelectionOp::Remove;
    }
    return std::nullopt;
}

/**
 * @brief Returns true if `candidatePath` equals `ancestorPath` or is a USD descendant under `ancestorPath + "/"`.
 */
[[nodiscard]] inline bool isSameOrDescendantPath(std::string_view candidatePath,
                                                 std::string_view ancestorPath) noexcept {
    if (ancestorPath.empty() || candidatePath.empty()) {
        return false;
    }
    if (candidatePath == ancestorPath) {
        return true;
    }
    if (candidatePath.size() <= ancestorPath.size() || !candidatePath.starts_with(ancestorPath)) {
        return false;
    }
    return ancestorPath == "/" || candidatePath[ancestorPath.size()] == '/';
}

/**
 * @brief Canonical selection target: either a whole USD prim (and descendants) or a specific PointInstancer element.
 */
struct SelectionItem {
    std::string primPath;
    int32_t pointInstanceIndex = -1; ///< -1 = whole prim (and descendants); >= 0 = specific PointInstancer index

    [[nodiscard]] bool isPointInstance() const noexcept {
        return pointInstanceIndex >= 0;
    }

    [[nodiscard]] bool isValid() const noexcept {
        return !primPath.empty();
    }

    [[nodiscard]] bool operator==(const SelectionItem&) const = default;
};

/**
 * @brief O(1) per-prim selection summary for Outliner rows and GPU mask building.
 */
struct PrimSelectionSummary {
    bool wholePrimSelected = false;
    uint32_t pointInstanceCount = 0;
    int32_t firstPointInstanceIndex = -1;
    int32_t primaryPointInstanceIndex = -1;
    bool containsPrimary = false;

    [[nodiscard]] bool isAnySelected() const noexcept {
        return wholePrimSelected || pointInstanceCount > 0;
    }

    [[nodiscard]] bool operator==(const PrimSelectionSummary&) const = default;
};

/**
 * @brief Filter options for CPU/GPU raycast picking and depth-layer cycling.
 */
struct RaycastPickFilter {
    bool skipTransparentGlass = false;
    std::vector<uint32_t> excludeSceneInstances;
};

/**
 * @brief Result of a world-space raycast pick against Scene geometry.
 */
struct RaycastPickHit {
    uint32_t sceneInstanceIndex = 0;
    uint32_t triangleIndex = 0;
    float distance = 0.0f;
    glm::vec3 worldPos{0.0f};
    SelectionItem item;
};

/**
 * @brief Ordered, deduplicated selection container with O(1) per-prim summaries and primary-ancestor queries.
 *
 * Invariants:
 * - Every stored item satisfies `item.isValid()` and normalizes negative `pointInstanceIndex` to `-1`.
 * - Items are unique by exact `SelectionItem` equality (`primPath`, `pointInstanceIndex`).
 * - The active/primary item is always `m_items.back()` when non-empty.
 * - `revision()` monotonically increments if and only if a mutation changes `m_items`.
 */
class SelectionSet {
public:
    SelectionSet() = default;

    bool clear();
    bool setSingle(const SelectionItem& item);
    bool setSingle(std::string_view primPath, int32_t pointInstanceIndex = -1);
    bool setItems(std::span<const SelectionItem> items);
    bool add(const SelectionItem& item);
    bool add(std::string_view primPath, int32_t pointInstanceIndex = -1);
    bool addItems(std::span<const SelectionItem> items);
    bool toggle(const SelectionItem& item);
    bool toggle(std::string_view primPath, int32_t pointInstanceIndex = -1);
    bool toggleItems(std::span<const SelectionItem> items);
    bool remove(const SelectionItem& item);
    bool remove(std::string_view primPath, int32_t pointInstanceIndex = -1);
    bool removeItems(std::span<const SelectionItem> items);
    bool apply(SelectionOp op, std::span<const SelectionItem> items);
    bool apply(SelectionOp op, const SelectionItem& item);

    [[nodiscard]] bool empty() const noexcept { return m_items.empty(); }
    [[nodiscard]] size_t size() const noexcept { return m_items.size(); }
    [[nodiscard]] const std::vector<SelectionItem>& items() const noexcept { return m_items; }

    [[nodiscard]] const SelectionItem* primary() const noexcept {
        return m_items.empty() ? nullptr : &m_items.back();
    }

    [[nodiscard]] const std::string& primaryPrimPath() const noexcept;
    [[nodiscard]] bool contains(const SelectionItem& item) const noexcept;
    [[nodiscard]] bool contains(std::string_view primPath, int32_t pointInstanceIndex = -1) const noexcept;
    [[nodiscard]] bool isItemPrimary(const SelectionItem& item) const noexcept;
    [[nodiscard]] bool isPrimSelected(std::string_view primPath) const noexcept;
    [[nodiscard]] PrimSelectionSummary getPrimSummary(std::string_view primPath) const noexcept;
    [[nodiscard]] bool isAncestorOfPrimary(std::string_view primPath) const noexcept;
    [[nodiscard]] uint64_t revision() const noexcept { return m_revision; }

    [[nodiscard]] bool operator==(const SelectionSet& other) const noexcept {
        return m_items == other.m_items;
    }

private:
    struct TransparentStringHash {
        using is_transparent = void;
        [[nodiscard]] size_t operator()(std::string_view sv) const noexcept {
            return std::hash<std::string_view>{}(sv);
        }
        [[nodiscard]] size_t operator()(const std::string& s) const noexcept {
            return std::hash<std::string_view>{}(s);
        }
        [[nodiscard]] size_t operator()(const char* s) const noexcept {
            return std::hash<std::string_view>{}(s);
        }
    };

    void rebuildIndices();
    bool commitIfChanged(std::vector<SelectionItem>&& nextItems);

    std::vector<SelectionItem> m_items;
    std::unordered_map<std::string, PrimSelectionSummary, TransparentStringHash, std::equal_to<>> m_primSummaries;
    std::unordered_set<std::string, TransparentStringHash, std::equal_to<>> m_primaryAncestors;
    uint64_t m_revision = 0;
};

} // namespace usd_vk
