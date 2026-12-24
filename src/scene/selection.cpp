#include "scene/selection.hpp"

#include <algorithm>
#include <functional>
#include <unordered_set>

namespace usd_vk {

namespace {

[[nodiscard]] SelectionItem normalizeItem(const SelectionItem& item) {
    return SelectionItem{
        item.primPath,
        (item.pointInstanceIndex < 0) ? -1 : item.pointInstanceIndex
    };
}

struct SelectionItemHash {
    [[nodiscard]] size_t operator()(const SelectionItem& item) const noexcept {
        const size_t h1 = std::hash<std::string>{}(item.primPath);
        const size_t h2 = std::hash<int32_t>{}(item.pointInstanceIndex);
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6u) + (h1 >> 2u));
    }
};

} // namespace

bool SelectionSet::clear() {
    if (m_items.empty()) {
        return false;
    }
    m_items.clear();
    m_primSummaries.clear();
    m_primaryAncestors.clear();
    ++m_revision;
    return true;
}

bool SelectionSet::setSingle(const SelectionItem& item) {
    if (!item.isValid()) {
        return clear();
    }
    std::vector<SelectionItem> next;
    next.reserve(1);
    next.push_back(normalizeItem(item));
    return commitIfChanged(std::move(next));
}

bool SelectionSet::setSingle(std::string_view primPath, int32_t pointInstanceIndex) {
    if (primPath.empty()) {
        return clear();
    }
    return setSingle(SelectionItem{std::string(primPath), pointInstanceIndex});
}

bool SelectionSet::setItems(std::span<const SelectionItem> items) {
    std::vector<SelectionItem> next;
    next.reserve(items.size());

    std::unordered_set<SelectionItem, SelectionItemHash> seen;
    seen.reserve(items.size());

    for (const SelectionItem& raw : items) {
        if (!raw.isValid()) {
            continue;
        }
        SelectionItem norm = normalizeItem(raw);
        if (seen.insert(norm).second) {
            next.push_back(std::move(norm));
        }
    }
    return commitIfChanged(std::move(next));
}

bool SelectionSet::add(const SelectionItem& item) {
    if (!item.isValid()) {
        return false;
    }
    const SelectionItem norm = normalizeItem(item);
    if (contains(norm)) {
        return false;
    }
    std::vector<SelectionItem> next = m_items;
    next.push_back(norm);
    return commitIfChanged(std::move(next));
}

bool SelectionSet::add(std::string_view primPath, int32_t pointInstanceIndex) {
    if (primPath.empty()) {
        return false;
    }
    return add(SelectionItem{std::string(primPath), pointInstanceIndex});
}

bool SelectionSet::addItems(std::span<const SelectionItem> items) {
    if (items.empty()) {
        return false;
    }

    std::vector<SelectionItem> next = m_items;
    next.reserve(m_items.size() + items.size());

    std::unordered_set<SelectionItem, SelectionItemHash> seen;
    seen.reserve(m_items.size() + items.size());
    for (const SelectionItem& existing : m_items) {
        seen.insert(existing);
    }

    bool appended = false;
    for (const SelectionItem& raw : items) {
        if (!raw.isValid()) {
            continue;
        }
        SelectionItem norm = normalizeItem(raw);
        if (seen.insert(norm).second) {
            next.push_back(std::move(norm));
            appended = true;
        }
    }
    if (!appended) {
        return false;
    }
    return commitIfChanged(std::move(next));
}

bool SelectionSet::toggle(const SelectionItem& item) {
    if (!item.isValid()) {
        return false;
    }
    const SelectionItem norm = normalizeItem(item);
    std::vector<SelectionItem> next;
    next.reserve(m_items.size() + 1);

    bool removed = false;
    for (const SelectionItem& existing : m_items) {
        if (existing == norm) {
            removed = true;
            continue;
        }
        next.push_back(existing);
    }
    if (!removed) {
        next.push_back(norm);
    }
    return commitIfChanged(std::move(next));
}

bool SelectionSet::toggle(std::string_view primPath, int32_t pointInstanceIndex) {
    if (primPath.empty()) {
        return false;
    }
    return toggle(SelectionItem{std::string(primPath), pointInstanceIndex});
}

bool SelectionSet::toggleItems(std::span<const SelectionItem> items) {
    if (items.empty()) {
        return false;
    }

    std::vector<SelectionItem> uniqueInput;
    uniqueInput.reserve(items.size());
    std::unordered_set<SelectionItem, SelectionItemHash> toggleSet;
    toggleSet.reserve(items.size());

    for (const SelectionItem& raw : items) {
        if (!raw.isValid()) {
            continue;
        }
        SelectionItem norm = normalizeItem(raw);
        if (toggleSet.insert(norm).second) {
            uniqueInput.push_back(std::move(norm));
        }
    }
    if (uniqueInput.empty()) {
        return false;
    }

    std::unordered_set<SelectionItem, SelectionItemHash> existingSet;
    existingSet.reserve(m_items.size());
    for (const SelectionItem& existing : m_items) {
        existingSet.insert(existing);
    }

    std::vector<SelectionItem> next;
    next.reserve(m_items.size() + uniqueInput.size());

    for (const SelectionItem& existing : m_items) {
        if (!toggleSet.contains(existing)) {
            next.push_back(existing);
        }
    }
    for (const SelectionItem& candidate : uniqueInput) {
        if (!existingSet.contains(candidate)) {
            next.push_back(candidate);
        }
    }
    return commitIfChanged(std::move(next));
}

bool SelectionSet::remove(const SelectionItem& item) {
    if (!item.isValid() || m_items.empty()) {
        return false;
    }
    const SelectionItem norm = normalizeItem(item);
    if (!contains(norm)) {
        return false;
    }
    std::vector<SelectionItem> next;
    next.reserve(m_items.size() - 1);
    for (const SelectionItem& existing : m_items) {
        if (existing != norm) {
            next.push_back(existing);
        }
    }
    return commitIfChanged(std::move(next));
}

bool SelectionSet::remove(std::string_view primPath, int32_t pointInstanceIndex) {
    if (primPath.empty() || m_items.empty()) {
        return false;
    }
    return remove(SelectionItem{std::string(primPath), pointInstanceIndex});
}

bool SelectionSet::removeItems(std::span<const SelectionItem> items) {
    if (items.empty() || m_items.empty()) {
        return false;
    }

    std::unordered_set<SelectionItem, SelectionItemHash> removeSet;
    removeSet.reserve(items.size());
    for (const SelectionItem& raw : items) {
        if (!raw.isValid()) {
            continue;
        }
        removeSet.insert(normalizeItem(raw));
    }
    if (removeSet.empty()) {
        return false;
    }

    std::vector<SelectionItem> next;
    next.reserve(m_items.size());
    for (const SelectionItem& existing : m_items) {
        if (!removeSet.contains(existing)) {
            next.push_back(existing);
        }
    }
    return commitIfChanged(std::move(next));
}

bool SelectionSet::apply(SelectionOp op, std::span<const SelectionItem> items) {
    switch (op) {
        case SelectionOp::Replace: return setItems(items);
        case SelectionOp::Add: return addItems(items);
        case SelectionOp::Toggle: return toggleItems(items);
        case SelectionOp::Remove: return removeItems(items);
    }
    return false;
}

bool SelectionSet::apply(SelectionOp op, const SelectionItem& item) {
    if (!item.isValid()) {
        if (op == SelectionOp::Replace) {
            return clear();
        }
        return false;
    }
    const SelectionItem single[1] = {item};
    return apply(op, std::span<const SelectionItem>(single, 1));
}

const std::string& SelectionSet::primaryPrimPath() const noexcept {
    static const std::string kEmpty;
    return m_items.empty() ? kEmpty : m_items.back().primPath;
}

bool SelectionSet::contains(const SelectionItem& item) const noexcept {
    if (!item.isValid()) {
        return false;
    }
    return contains(std::string_view(item.primPath), item.pointInstanceIndex);
}

bool SelectionSet::contains(std::string_view primPath, int32_t pointInstanceIndex) const noexcept {
    if (primPath.empty()) {
        return false;
    }
    const auto it = m_primSummaries.find(primPath);
    if (it == m_primSummaries.end()) {
        return false;
    }
    const int32_t normIdx = (pointInstanceIndex < 0) ? -1 : pointInstanceIndex;
    const PrimSelectionSummary& summary = it->second;
    if (normIdx < 0) {
        return summary.wholePrimSelected;
    }
    if (summary.pointInstanceCount == 0) {
        return false;
    }
    if (summary.firstPointInstanceIndex == normIdx || summary.primaryPointInstanceIndex == normIdx) {
        return true;
    }
    if (summary.pointInstanceCount == 1) {
        return false;
    }
    return std::ranges::any_of(m_items, [&](const SelectionItem& existing) {
        return existing.pointInstanceIndex == normIdx && existing.primPath == primPath;
    });
}

bool SelectionSet::isItemPrimary(const SelectionItem& item) const noexcept {
    if (m_items.empty() || !item.isValid()) {
        return false;
    }
    const int32_t normIdx = (item.pointInstanceIndex < 0) ? -1 : item.pointInstanceIndex;
    const SelectionItem& back = m_items.back();
    return back.pointInstanceIndex == normIdx && back.primPath == item.primPath;
}

bool SelectionSet::isPrimSelected(std::string_view primPath) const noexcept {
    if (primPath.empty()) {
        return false;
    }
    return m_primSummaries.find(primPath) != m_primSummaries.end();
}

PrimSelectionSummary SelectionSet::getPrimSummary(std::string_view primPath) const noexcept {
    if (primPath.empty()) {
        return {};
    }
    const auto it = m_primSummaries.find(primPath);
    return (it != m_primSummaries.end()) ? it->second : PrimSelectionSummary{};
}

bool SelectionSet::isAncestorOfPrimary(std::string_view primPath) const noexcept {
    if (primPath.empty()) {
        return false;
    }
    return m_primaryAncestors.find(primPath) != m_primaryAncestors.end();
}

void SelectionSet::rebuildIndices() {
    m_primSummaries.clear();
    m_primaryAncestors.clear();

    if (m_items.empty()) {
        return;
    }

    m_primSummaries.reserve(m_items.size());
    const size_t lastIdx = m_items.size() - 1;

    for (size_t i = 0; i < m_items.size(); ++i) {
        const SelectionItem& item = m_items[i];
        PrimSelectionSummary& summary = m_primSummaries[item.primPath];
        if (item.isPointInstance()) {
            if (summary.pointInstanceCount == 0) {
                summary.firstPointInstanceIndex = item.pointInstanceIndex;
            }
            ++summary.pointInstanceCount;
        } else {
            summary.wholePrimSelected = true;
        }
        if (i == lastIdx) {
            summary.containsPrimary = true;
            if (item.isPointInstance()) {
                summary.primaryPointInstanceIndex = item.pointInstanceIndex;
            }
        }
    }

    const std::string& primaryPath = m_items.back().primPath;
    if (primaryPath.size() > 1 && primaryPath[0] == '/') {
        m_primaryAncestors.emplace("/");
    }
    size_t slashPos = primaryPath.find('/', 1);
    while (slashPos != std::string::npos) {
        if (slashPos > 0) {
            m_primaryAncestors.emplace(primaryPath.substr(0, slashPos));
        }
        slashPos = primaryPath.find('/', slashPos + 1);
    }
}

bool SelectionSet::commitIfChanged(std::vector<SelectionItem>&& nextItems) {
    if (nextItems == m_items) {
        return false;
    }
    m_items = std::move(nextItems);
    rebuildIndices();
    ++m_revision;
    return true;
}

} // namespace usd_vk
