#pragma once

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "ImGuiFileDialog.h"
#include "app/application.hpp"
#include "camera/camera.hpp"
#include "imgui.h"
#include "imgui_internal.h"
#include "render/gi/gi_types.hpp"
#include "render/gi/temporal_upscaler.hpp"
#include "render/renderer.hpp"
#include "render/vulkan_context.hpp"
#include "render/vulkan_swapchain.hpp"
#include "scene/scene.hpp"
#include "ui/imgui_context.hpp"
#include "ui/imgui_test_hooks.hpp"
#include "ui/imgui_ui.hpp"

#include <GLFW/glfw3.h>
#include <glm/glm.hpp>
#include <glm/gtc/constants.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace usd_vk::gui_test {

constexpr int kGuiWidth  = 1280;
constexpr int kGuiHeight = 720;

inline std::filesystem::path dataPath(const char* relPath) {
    return std::filesystem::path(TEST_DATA_DIR) / relPath;
}

inline std::filesystem::path scenePath(const char* filename) {
    return std::filesystem::path(TEST_DATA_DIR) / "scenes" / filename;
}

inline std::string readEnvVar(const char* name) {
    if (!name || name[0] == '\0') {
        return {};
    }
#if defined(_MSC_VER)
    char* buf = nullptr;
    size_t len = 0;
    if (_dupenv_s(&buf, &len, name) != 0 || buf == nullptr) {
        return {};
    }
    std::string value(buf);
    std::free(buf);
    return value;
#else
    const char* val = std::getenv(name);
    return (val != nullptr) ? std::string(val) : std::string{};
#endif
}

inline bool hasDisplayEnvironment() {
    return !readEnvVar("DISPLAY").empty() || !readEnvVar("WAYLAND_DISPLAY").empty();
}

inline std::string jsonEscape(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 8u);
    for (unsigned char ch : input) {
        switch (ch) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (ch < 0x20u) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
    return out;
}

/**
 * @brief Zero-production-overhead GUI interaction coverage ledger.
 *
 * Accumulates unique menus, menu items, windows, buttons, checkboxes, sliders, combos,
 * selectables, tree nodes, and text inputs exercised by GuiHumanDriver across the test run.
 * Emits a JSON report on process exit ONLY when opt-in env var `USD_VK_GUI_COVERAGE_JSON`
 * is set to a non-empty path (zero repo or /tmp litter on normal test runs).
 */
class GuiCoverageLedger {
public:
    struct Counts {
        size_t menus = 0;
        size_t menuItems = 0;
        size_t windows = 0;
        size_t buttons = 0;
        size_t checkboxes = 0;
        size_t sliders = 0;
        size_t combos = 0;
        size_t selectables = 0;
        size_t treeNodes = 0;
        size_t textInputs = 0;

        [[nodiscard]] size_t total() const noexcept {
            return menus + menuItems + windows + buttons + checkboxes +
                   sliders + combos + selectables + treeNodes + textInputs;
        }
    };

    explicit GuiCoverageLedger(bool autoFlushOnExit = false) noexcept
        : m_autoFlushOnExit(autoFlushOnExit) {}

    ~GuiCoverageLedger() {
        if (!m_autoFlushOnExit) {
            return;
        }
        try {
            const std::string outPath = readEnvVar("USD_VK_GUI_COVERAGE_JSON");
            if (!outPath.empty()) {
                (void)writeJsonToPath(std::filesystem::path(outPath));
            }
        } catch (...) {
            // Never throw during static teardown
        }
    }

    GuiCoverageLedger(const GuiCoverageLedger&) = delete;
    GuiCoverageLedger& operator=(const GuiCoverageLedger&) = delete;

    static GuiCoverageLedger& instance() {
        static GuiCoverageLedger s_instance(/*autoFlushOnExit=*/true);
        return s_instance;
    }

    void recordMenu(std::string_view name) {
        if (name.empty()) {
            return;
        }
        std::scoped_lock lock(m_mutex);
        m_menus.emplace(name);
    }

    void recordMenuItem(std::string_view path) {
        if (path.empty()) {
            return;
        }
        std::scoped_lock lock(m_mutex);
        m_menuItems.emplace(path);
    }

    void recordWindow(std::string_view windowName) {
        if (windowName.empty() || windowName.starts_with("##")) {
            return;
        }
        std::scoped_lock lock(m_mutex);
        m_windows.emplace(windowName);
    }

    void recordButton(std::string_view windowName, std::string_view label) {
        insertQualified(m_buttons, windowName, label);
    }

    void recordCheckbox(std::string_view windowName, std::string_view label) {
        insertQualified(m_checkboxes, windowName, label);
    }

    void recordSlider(std::string_view windowName, std::string_view label) {
        insertQualified(m_sliders, windowName, label);
    }

    void recordCombo(std::string_view windowName, std::string_view label) {
        insertQualified(m_combos, windowName, label);
    }

    void recordSelectable(std::string_view windowName, std::string_view label) {
        insertQualified(m_selectables, windowName, label);
    }

    void recordTreeNode(std::string_view windowName, std::string_view label) {
        insertQualified(m_treeNodes, windowName, label);
    }

    void recordTextInput(std::string_view windowName, std::string_view label) {
        insertQualified(m_textInputs, windowName, label);
    }

    [[nodiscard]] Counts counts() const {
        std::scoped_lock lock(m_mutex);
        return Counts{
            .menus = m_menus.size(),
            .menuItems = m_menuItems.size(),
            .windows = m_windows.size(),
            .buttons = m_buttons.size(),
            .checkboxes = m_checkboxes.size(),
            .sliders = m_sliders.size(),
            .combos = m_combos.size(),
            .selectables = m_selectables.size(),
            .treeNodes = m_treeNodes.size(),
            .textInputs = m_textInputs.size(),
        };
    }

    [[nodiscard]] bool hasMenuItem(std::string_view path) const {
        std::scoped_lock lock(m_mutex);
        return m_menuItems.find(std::string(path)) != m_menuItems.end();
    }

    [[nodiscard]] bool hasSelectableContaining(std::string_view needle) const {
        std::scoped_lock lock(m_mutex);
        for (const auto& entry : m_selectables) {
            if (entry.find(needle) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::string toJson() const {
        std::scoped_lock lock(m_mutex);
        const Counts c{
            .menus = m_menus.size(),
            .menuItems = m_menuItems.size(),
            .windows = m_windows.size(),
            .buttons = m_buttons.size(),
            .checkboxes = m_checkboxes.size(),
            .sliders = m_sliders.size(),
            .combos = m_combos.size(),
            .selectables = m_selectables.size(),
            .treeNodes = m_treeNodes.size(),
            .textInputs = m_textInputs.size(),
        };

        auto emitArray = [](std::ostringstream& os, const char* key,
                            const std::set<std::string>& items, bool trailingComma) {
            os << "  \"" << key << "\": [";
            bool first = true;
            for (const auto& item : items) {
                if (!first) {
                    os << ",";
                }
                os << "\n    \"" << jsonEscape(item) << "\"";
                first = false;
            }
            if (!items.empty()) {
                os << "\n  ";
            }
            os << "]" << (trailingComma ? ",\n" : "\n");
        };

        std::ostringstream os;
        os << "{\n";
        os << "  \"schema_version\": 1,\n";
        os << "  \"counts\": {\n";
        os << "    \"menus\": " << c.menus << ",\n";
        os << "    \"menu_items\": " << c.menuItems << ",\n";
        os << "    \"windows\": " << c.windows << ",\n";
        os << "    \"buttons\": " << c.buttons << ",\n";
        os << "    \"checkboxes\": " << c.checkboxes << ",\n";
        os << "    \"sliders\": " << c.sliders << ",\n";
        os << "    \"combos\": " << c.combos << ",\n";
        os << "    \"selectables\": " << c.selectables << ",\n";
        os << "    \"tree_nodes\": " << c.treeNodes << ",\n";
        os << "    \"text_inputs\": " << c.textInputs << ",\n";
        os << "    \"total_unique_interactions\": " << c.total() << "\n";
        os << "  },\n";
        emitArray(os, "menus", m_menus, true);
        emitArray(os, "menu_items", m_menuItems, true);
        emitArray(os, "windows", m_windows, true);
        emitArray(os, "buttons", m_buttons, true);
        emitArray(os, "checkboxes", m_checkboxes, true);
        emitArray(os, "sliders", m_sliders, true);
        emitArray(os, "combos", m_combos, true);
        emitArray(os, "selectables", m_selectables, true);
        emitArray(os, "tree_nodes", m_treeNodes, true);
        emitArray(os, "text_inputs", m_textInputs, false);
        os << "}\n";
        return os.str();
    }

    [[nodiscard]] bool writeJsonToPath(const std::filesystem::path& path) const {
        if (path.empty()) {
            return false;
        }
        std::error_code ec;
        if (std::filesystem::is_symlink(path, ec) || std::filesystem::is_directory(path, ec)) {
            return false;
        }
        if (path.has_parent_path()) {
            const auto parent = path.parent_path();
            if (!parent.empty()) {
                std::filesystem::create_directories(parent, ec);
                if (ec && !std::filesystem::is_directory(parent, ec)) {
                    return false;
                }
            }
        }
        const std::string payload = toJson();
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        ofs.flush();
        return ofs.good();
    }

private:
    void insertQualified(std::set<std::string>& bucket,
                         std::string_view windowName,
                         std::string_view label) {
        if (label.empty()) {
            return;
        }
        std::string key;
        if (!windowName.empty() && !windowName.starts_with("##")) {
            key.reserve(windowName.size() + 2u + label.size());
            key.append(windowName);
            key.append("::");
        }
        key.append(label);
        std::scoped_lock lock(m_mutex);
        bucket.insert(std::move(key));
    }

    bool m_autoFlushOnExit = false;
    mutable std::mutex m_mutex;
    std::set<std::string> m_menus;
    std::set<std::string> m_menuItems;
    std::set<std::string> m_windows;
    std::set<std::string> m_buttons;
    std::set<std::string> m_checkboxes;
    std::set<std::string> m_sliders;
    std::set<std::string> m_combos;
    std::set<std::string> m_selectables;
    std::set<std::string> m_treeNodes;
    std::set<std::string> m_textInputs;
};

#define INIT_APP_OR_SKIP(app, title, w, h, val, headless)                         \
    do {                                                                          \
        if (!usd_vk::gui_test::hasDisplayEnvironment()) {                         \
            SKIP("No X11/Wayland display available for GUI test");                \
        }                                                                         \
        (app).setInputLockedForTesting(true);                                     \
        REQUIRE((app).initialize((title), (w), (h), (val), (headless)));          \
    } while (0)

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(std::filesystem::path p) : path(std::move(p)) {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;
};

struct ImageMetrics {
    float meanLum       = 0.0f;
    uint32_t nonFinite  = 0u;
    uint32_t pixelCount = 0u;
};

inline ImageMetrics analyzeHDR(const std::vector<float>& rgba) {
    ImageMetrics m{};
    double lumSum = 0.0;
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
        const float r = rgba[i + 0];
        const float g = rgba[i + 1];
        const float b = rgba[i + 2];
        if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
            ++m.nonFinite;
            continue;
        }
        lumSum += 0.2126 * r + 0.7152 * g + 0.0722 * b;
        ++m.pixelCount;
    }
    if (m.pixelCount > 0u) {
        m.meanLum = static_cast<float>(lumSum / static_cast<double>(m.pixelCount));
    }
    return m;
}

inline float meanAbsDiffRGBA8(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.size() != b.size() || a.empty()) {
        return 0.0f;
    }
    double sum = 0.0;
    size_t count = 0;
    for (size_t i = 0; i + 3 < a.size(); i += 4) {
        sum += std::abs(static_cast<int>(a[i + 0]) - static_cast<int>(b[i + 0]));
        sum += std::abs(static_cast<int>(a[i + 1]) - static_cast<int>(b[i + 1]));
        sum += std::abs(static_cast<int>(a[i + 2]) - static_cast<int>(b[i + 2]));
        count += 3;
    }
    return (count > 0) ? static_cast<float>(sum / (static_cast<double>(count) * 255.0)) : 0.0f;
}

inline float meanAbsDiffHDR(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.size() != b.size() || a.empty()) {
        return 0.0f;
    }
    double sum = 0.0;
    size_t count = 0;
    for (size_t i = 0; i + 3 < a.size(); i += 4) {
        for (size_t c = 0; c < 3; ++c) {
            const float va = a[i + c];
            const float vb = b[i + c];
            if (std::isfinite(va) && std::isfinite(vb)) {
                sum += std::abs(va - vb);
                ++count;
            }
        }
    }
    return (count > 0) ? static_cast<float>(sum / static_cast<double>(count)) : 0.0f;
}

inline size_t totalSceneTriangles(const Scene& scene) {
    size_t tris = 0;
    for (const auto& mesh : scene.getMeshes()) {
        tris += mesh.getTriangleCount();
    }
    return tris;
}

/**
 * @brief Exact per-frame widget geometry and state captured via Dear ImGui native test hooks.
 */
struct RecordedWidget {
    ImGuiID id = 0;
    std::string windowName;
    std::string rootWindowName;
    std::string label;
    ImRect rectNav{};             // Interactive hit/grab rect (bb passed to ItemAdd)
    ImRect rectFull{};            // Full item rect including label (itemData->Rect)
    ImRect windowInnerClipRect{}; // Visible scrollable area of owning window
    ImRect windowOuterClipRect{}; // Outer visible rect including title bar & close button
    ImGuiItemFlags itemFlags = 0;
    ImGuiItemStatusFlags statusFlags = 0;
    bool isTitleBarLayer = false;
    int orderIndex = 0;

    [[nodiscard]] bool isDisabled() const noexcept {
        return (itemFlags & ImGuiItemFlags_Disabled) != 0;
    }
    [[nodiscard]] bool isChecked() const noexcept {
        return (statusFlags & ImGuiItemStatusFlags_Checked) != 0;
    }
    [[nodiscard]] bool isOpened() const noexcept {
        return (statusFlags & ImGuiItemStatusFlags_Opened) != 0;
    }
    [[nodiscard]] ImVec2 safeClickCenter() const noexcept {
        const ImRect& clip = isTitleBarLayer ? windowOuterClipRect : windowInnerClipRect;
        ImVec2 c = rectNav.GetCenter();
        if (clip.GetWidth() > 8.0f) {
            c.x = std::clamp(c.x, clip.Min.x + 4.0f, clip.Max.x - 4.0f);
        }
        if (clip.GetHeight() > 8.0f) {
            c.y = std::clamp(c.y, clip.Min.y + 4.0f, clip.Max.y - 4.0f);
        }
        return c;
    }
};

/**
 * @brief RAII widget-rect recorder attached to ::ImGuiContext::TestEngine.
 *
 * Captures exact DPI-scaled rects, clip rects, labels, and status flags for every
 * Dear ImGui widget in 1 frame with zero hardcoded offsets and zero pixel-sweep probing.
 */
class WidgetRectTracker final : public IImGuiWidgetRecorder {
public:
    explicit WidgetRectTracker(Application& app) : m_app(app) {
        attach();
    }

    ~WidgetRectTracker() override {
        detach();
    }

    void attach() {
        if (m_attached) {
            return;
        }
        if (!m_app.isInitialized() || !m_app.getImGuiContext() || !m_app.getImGuiContext()->isInitialized()) {
            return;
        }
        auto* ctx = static_cast<::ImGuiContext*>(m_app.getImGuiContext()->getRawContext());
        if (!ctx) {
            return;
        }
        m_ctx = ctx;
        m_prevTestEngine = ctx->TestEngine;
        m_prevHookItems = ctx->TestEngineHookItems;
        ctx->TestEngine = this;
        ctx->TestEngineHookItems = true;

        ImGuiContextHook hook{};
        hook.Type = ImGuiContextHookType_NewFramePre;
        hook.UserData = this;
        hook.Callback = &WidgetRectTracker::onNewFramePre;
        m_hookId = ImGui::AddContextHook(ctx, &hook);
        m_attached = true;
    }

    void detach() {
        if (!m_attached) {
            return;
        }
        // Only touch ::ImGuiContext if the Application's ImGuiContext is still alive.
        if (m_app.isInitialized() && m_app.getImGuiContext() &&
            m_app.getImGuiContext()->isInitialized() &&
            m_app.getImGuiContext()->getRawContext() == m_ctx &&
            m_ctx != nullptr) {
            if (m_hookId != 0) {
                ImGui::RemoveContextHook(m_ctx, m_hookId);
            }
            m_ctx->TestEngine = m_prevTestEngine;
            m_ctx->TestEngineHookItems = m_prevHookItems;
        }
        m_ctx = nullptr;
        m_hookId = 0;
        m_attached = false;
    }

    void clear() {
        m_widgets.clear();
        m_idToIndex.clear();
    }

    void onItemAdd(::ImGuiContext* ctx,
                   ImGuiID id,
                   const ImRect& bb,
                   const ImGuiLastItemData* itemData) override {
        if (!ctx || !ctx->CurrentWindow || id == 0) {
            return;
        }
        ImGuiWindow* win = ctx->CurrentWindow;

        RecordedWidget w{};
        w.id = id;
        w.windowName = win->Name ? win->Name : "";
        w.rootWindowName = (win->RootWindow && win->RootWindow->Name) ? win->RootWindow->Name : w.windowName;
        w.rectNav = bb;
        w.rectFull = itemData ? itemData->Rect : bb;
        w.windowInnerClipRect = win->InnerClipRect;
        w.windowOuterClipRect = win->OuterRectClipped;
        w.itemFlags = itemData ? itemData->ItemFlags : 0;
        w.statusFlags = itemData ? itemData->StatusFlags : 0;
        w.isTitleBarLayer = (win->DC.NavLayerCurrent == ImGuiNavLayer_Menu);
        w.orderIndex = static_cast<int>(m_widgets.size());

        const size_t idx = m_widgets.size();
        m_widgets.push_back(std::move(w));
        m_idToIndex[id] = idx;
    }

    void onItemInfo(::ImGuiContext* /*ctx*/,
                    ImGuiID id,
                    const char* label,
                    ImGuiItemStatusFlags flags) override {
        auto it = m_idToIndex.find(id);
        if (it == m_idToIndex.end() || it->second >= m_widgets.size()) {
            return;
        }
        RecordedWidget& w = m_widgets[it->second];
        w.statusFlags |= flags;
        if (label && label[0] != '\0') {
            w.label = label;
        }
    }

    [[nodiscard]] const std::vector<RecordedWidget>& widgets() const noexcept {
        return m_widgets;
    }

    [[nodiscard]] std::optional<RecordedWidget> findById(const std::string& windowName,
                                                         ImGuiID id) const {
        for (const auto& w : m_widgets) {
            if (w.id == id && (windowName.empty() || w.windowName == windowName || w.rootWindowName == windowName)) {
                return w;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<RecordedWidget> find(const std::string& windowName,
                                                     const std::string& labelOrSubstring,
                                                     int occurrence = 0,
                                                     bool allowRootWindowMatch = true) const {
        auto windowMatches = [&](const RecordedWidget& w) {
            if (windowName.empty()) {
                return true;
            }
            if (w.windowName == windowName) {
                return true;
            }
            return allowRootWindowMatch && w.rootWindowName == windowName;
        };

        // Pass 1: Exact label match
        {
            int seen = 0;
            for (const auto& w : m_widgets) {
                if (windowMatches(w) && w.label == labelOrSubstring) {
                    if (seen == occurrence) {
                        return w;
                    }
                    ++seen;
                }
            }
        }

        // Pass 2: Exact ImGuiID match via ImGuiWindow::GetID(label)
        // Handles widgets that skip IMGUI_TEST_ENGINE_ITEM_INFO (Combo, CloseButton "#CLOSE",
        // and clipped buttons/sliders/inputs below the fold in scrolled windows).
        if (!windowName.empty() && occurrence == 0) {
            if (ImGuiWindow* win = ImGui::FindWindowByName(windowName.c_str())) {
                const ImGuiID targetId = win->GetID(labelOrSubstring.c_str());
                for (const auto& w : m_widgets) {
                    if (w.windowName == windowName && w.id == targetId) {
                        return w;
                    }
                }
            }
        }

        // Pass 3: Substring match on visible label
        {
            int seen = 0;
            for (const auto& w : m_widgets) {
                if (windowMatches(w) && !w.label.empty() &&
                    w.label.find(labelOrSubstring) != std::string::npos) {
                    if (seen == occurrence) {
                        return w;
                    }
                    ++seen;
                }
            }
        }

        return std::nullopt;
    }

    /**
     * @brief Find the "##vis" visibility checkbox paired with a Scene Outliner tree node.
     */
    [[nodiscard]] std::optional<RecordedWidget> findOutlinerVisCheckbox(const std::string& primLabel) const {
        const auto tree = find("Scene Outliner", primLabel, 0, true);
        if (!tree.has_value()) {
            return std::nullopt;
        }
        const float targetY = tree->rectNav.GetCenter().y;
        // "##vis" is emitted immediately before TreeNodeEx("##node", ..., primLabel) on the same row.
        for (int i = tree->orderIndex - 1; i >= 0; --i) {
            const auto& prev = m_widgets[static_cast<size_t>(i)];
            if (prev.windowName != tree->windowName && prev.rootWindowName != "Scene Outliner") {
                continue;
            }
            if (prev.label == "##vis" && std::abs(prev.rectNav.GetCenter().y - targetY) < 12.0f) {
                return prev;
            }
        }
        return std::nullopt;
    }

private:
    static void onNewFramePre(::ImGuiContext* /*ctx*/, ImGuiContextHook* hook) {
        if (hook && hook->UserData) {
            static_cast<WidgetRectTracker*>(hook->UserData)->clear();
        }
    }

    Application& m_app;
    ::ImGuiContext* m_ctx = nullptr;
    void* m_prevTestEngine = nullptr;
    bool m_prevHookItems = false;
    ImGuiID m_hookId = 0;
    bool m_attached = false;
    std::vector<RecordedWidget> m_widgets;
    std::unordered_map<ImGuiID, size_t> m_idToIndex;
};

/**
 * @brief Zero-mock human-operation GUI driver built on WidgetRectTracker.
 *
 * Every interaction executes real cursor moves, mouse clicks/drags, wheel scrolls,
 * and keyboard/text events over real rendered frames.
 */
class GuiHumanDriver {
public:
    explicit GuiHumanDriver(Application& app) : m_app(app), m_tracker(app) {}

    [[nodiscard]] WidgetRectTracker& tracker() noexcept { return m_tracker; }
    [[nodiscard]] const WidgetRectTracker& tracker() const noexcept { return m_tracker; }

    void detachTracker() { m_tracker.detach(); }

    void step(int count = 1, float dt = 1.0f / 60.0f) {
        for (int i = 0; i < count; ++i) {
            REQUIRE(m_app.stepSingleFrame(dt));
        }
    }

    void moveCursor(float x, float y, int frames = 1, float dt = 1.0f / 60.0f) {
        m_app.simulateCursorPos(static_cast<double>(x), static_cast<double>(y));
        if (frames > 0) {
            step(frames, dt);
        }
    }

    void clickAt(float x, float y, int mods = 0, float dt = 1.0f / 60.0f) {
        m_app.simulateCursorPos(static_cast<double>(x), static_cast<double>(y));
        step(1, dt);
        m_app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, mods);
        step(1, dt);
        m_app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
        step(1, dt);
    }

    void doubleClickAt(float x, float y, float dt = 1.0f / 60.0f) {
        m_app.simulateCursorPos(static_cast<double>(x), static_cast<double>(y));
        step(1, dt);
        m_app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
        step(1, dt);
        m_app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
        step(1, dt);
        m_app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
        step(1, dt);
        m_app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
        step(1, dt);
    }

    void dragMouse(int button,
                   int mods,
                   float x0,
                   float y0,
                   float dxTotal,
                   float dyTotal,
                   int steps = 6,
                   float dt = 1.0f / 60.0f) {
        m_app.simulateCursorPos(static_cast<double>(x0), static_cast<double>(y0));
        step(1, dt);
        m_app.simulateMouseButton(button, GLFW_PRESS, mods);
        step(1, dt);
        const int clampedSteps = std::max(1, steps);
        for (int i = 1; i <= clampedSteps; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(clampedSteps);
            m_app.simulateCursorPos(static_cast<double>(x0 + dxTotal * t),
                                    static_cast<double>(y0 + dyTotal * t));
            step(1, dt);
        }
        m_app.simulateMouseButton(button, GLFW_RELEASE, 0);
        step(1, dt);
    }

    void performViewportDrag(int button,
                             int mods,
                             double x0,
                             double y0,
                             double dxTotal,
                             double dyTotal,
                             int steps,
                             ViewportDragMode expectedMode,
                             float dt = 1.0f / 60.0f) {
        m_app.simulateCursorPos(x0, y0);
        step(1, dt);
        m_app.simulateMouseButton(button, GLFW_PRESS, mods);
        REQUIRE(m_app.getActiveDragMode() == expectedMode);
        REQUIRE(m_app.isMouseDragging());
        const int clampedSteps = std::max(1, steps);
        for (int i = 1; i <= clampedSteps; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(clampedSteps);
            m_app.simulateCursorPos(x0 + dxTotal * t, y0 + dyTotal * t);
            step(1, dt);
        }
        m_app.simulateMouseButton(button, GLFW_RELEASE, 0);
        REQUIRE(m_app.getActiveDragMode() == ViewportDragMode::None);
        REQUIRE_FALSE(m_app.isMouseDragging());
    }

    /**
     * @brief Advance simulated time beyond io.MouseDoubleClickTime so distinct clicks/drags
     *        at the same coordinates are not coalesced into a double-click.
     */
    void waitPastDoubleClickWindow() {
        step(2, 0.22f);
    }

    void pressKey(int key, int mods = 0, float dt = 1.0f / 60.0f) {
        m_app.simulateKey(key, GLFW_PRESS, mods);
        step(1, dt);
        m_app.simulateKey(key, GLFW_RELEASE, 0);
        step(1, dt);
    }

    void repeatKey(int key, int repeatCount, int mods = 0, float dt = 1.0f / 60.0f) {
        m_app.simulateKey(key, GLFW_PRESS, mods);
        step(1, dt);
        for (int i = 0; i < repeatCount; ++i) {
            m_app.simulateKey(key, GLFW_REPEAT, mods);
            step(1, dt);
        }
        m_app.simulateKey(key, GLFW_RELEASE, 0);
        step(1, dt);
    }

    static std::set<ImGuiWindow*> collectActivePopups() {
        std::set<ImGuiWindow*> out;
        ::ImGuiContext* g = ImGui::GetCurrentContext();
        if (!g) {
            return out;
        }
        for (int i = 0; i < g->OpenPopupStack.Size; ++i) {
            ImGuiWindow* w = g->OpenPopupStack[i].Window;
            if (w && w->Active && !w->Hidden) {
                out.insert(w);
            }
        }
        return out;
    }

    static ImGuiWindow* findNewPopup(const std::set<ImGuiWindow*>& before) {
        ::ImGuiContext* g = ImGui::GetCurrentContext();
        if (!g) {
            return nullptr;
        }
        for (int i = g->OpenPopupStack.Size - 1; i >= 0; --i) {
            ImGuiWindow* w = g->OpenPopupStack[i].Window;
            if (w && w->Active && !w->Hidden && !before.contains(w)) {
                return w;
            }
        }
        return nullptr;
    }

    void dismissPopupsViaEscape(float dt = 1.0f / 60.0f) {
        for (int i = 0; i < 6; ++i) {
            if (!m_app.isRunning() || !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
                break;
            }
            pressKey(GLFW_KEY_ESCAPE, 0, dt);
        }
    }

    /**
     * @brief Close any open menu/combo popups by clicking open viewport space (guaranteed even when
     *        a newly opened floating panel took focus away from a menu popup), falling back to Esc.
     */
    void dismissAllPopups(float dt = 1.0f / 60.0f) {
        for (int attempt = 0; attempt < 4; ++attempt) {
            if (!m_app.isRunning() || !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
                return;
            }
            // Find an open viewport point not inside any active ImGui window/popup.
            const ImGuiViewport* vp = ImGui::GetMainViewport();
            const float x0 = vp ? vp->WorkPos.x : 0.0f;
            const float y0 = vp ? vp->WorkPos.y : 24.0f;
            const float vw = vp ? vp->WorkSize.x : 1280.0f;
            const float vh = vp ? vp->WorkSize.y : 696.0f;

            ImVec2 safePt(x0 + vw * 0.5f, y0 + vh * 0.5f);
            ::ImGuiContext* g = ImGui::GetCurrentContext();
            if (g) {
                const float xs[5] = {0.50f, 0.42f, 0.58f, 0.35f, 0.65f};
                const float ys[5] = {0.50f, 0.72f, 0.30f, 0.80f, 0.22f};
                bool found = false;
                for (float fy : ys) {
                    for (float fx : xs) {
                        const ImVec2 cand(x0 + vw * fx, y0 + vh * fy);
                        bool hit = false;
                        for (int i = 0; i < g->Windows.Size; ++i) {
                            ImGuiWindow* w = g->Windows[i];
                            if (w && w->Active && !w->Hidden && w->Rect().Contains(cand)) {
                                hit = true;
                                break;
                            }
                        }
                        if (!hit) {
                            safePt = cand;
                            found = true;
                            break;
                        }
                    }
                    if (found) {
                        break;
                    }
                }
            }
            clickAt(safePt.x, safePt.y, 0, dt);
        }
        dismissPopupsViaEscape(dt);
    }

    void moveCursorToOpenViewport(float dt = 1.0f / 60.0f) {
        // Pick a viewport point not covered by any active ImGui window.
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        const float cx = vp ? (vp->WorkPos.x + vp->WorkSize.x * 0.55f) : 700.0f;
        const float cy = vp ? (vp->WorkPos.y + vp->WorkSize.y * 0.55f) : 380.0f;
        moveCursor(cx, cy, 1, dt);
    }

    [[nodiscard]] std::optional<RecordedWidget> findWidget(const std::string& windowName,
                                                           const std::string& labelOrSubstring,
                                                           int occurrence = 0,
                                                           bool allowRootWindowMatch = true) const {
        return m_tracker.find(windowName, labelOrSubstring, occurrence, allowRootWindowMatch);
    }

    /**
     * @brief Bring window to front if occluded and scroll widget into visible clip rect via mouse wheel.
     */
    RecordedWidget ensureWidgetVisible(const std::string& windowName,
                                       const std::string& labelOrSubstring,
                                       int occurrence = 0,
                                       bool allowRootWindowMatch = true,
                                       float dt = 1.0f / 60.0f) {
        auto maybe = findWidget(windowName, labelOrSubstring, occurrence, allowRootWindowMatch);
        REQUIRE(maybe.has_value());
        RecordedWidget w = *maybe;

        ImGuiWindow* targetWin = ImGui::FindWindowByName(w.windowName.c_str());
        REQUIRE(targetWin != nullptr);

        // 1. Focus / z-order check: if a higher-z floating window occludes the target rect,
        //    click an unobstructed corner of targetWin or drag the occluder aside.
        ::ImGuiContext* g = ImGui::GetCurrentContext();
        if (g && targetWin->RootWindow && !(targetWin->Flags & ImGuiWindowFlags_Popup)) {
            const ImVec2 probe = w.safeClickCenter();
            ImGuiWindow* occluder = nullptr;
            bool pastTarget = false;
            for (int i = 0; i < g->Windows.Size; ++i) {
                ImGuiWindow* cur = g->Windows[i];
                if (!cur || !cur->Active || cur->Hidden || (cur->Flags & ImGuiWindowFlags_ChildWindow)) {
                    continue;
                }
                if (cur == targetWin->RootWindow) {
                    pastTarget = true;
                    continue;
                }
                if (pastTarget && cur->Rect().Contains(probe)) {
                    occluder = cur;
                    break;
                }
            }
            if (occluder != nullptr) {
                // Click a non-occluded title bar corner of targetWin if available,
                // otherwise drag the occluder's title bar out of the way.
                const ImRect tb = targetWin->RootWindow->TitleBarRect();
                const ImVec2 tbClick(tb.Min.x + std::min(48.0f, tb.GetWidth() * 0.4f), tb.GetCenter().y);
                if (!occluder->Rect().Contains(tbClick)) {
                    clickAt(tbClick.x, tbClick.y, 0, dt);
                } else {
                    const ImRect occTb = occluder->TitleBarRect();
                    dragMouse(GLFW_MOUSE_BUTTON_LEFT, 0,
                              occTb.Min.x + 48.0f, occTb.GetCenter().y,
                              -220.0f, 0.0f, 6, dt);
                }
                maybe = findWidget(windowName, labelOrSubstring, occurrence, allowRootWindowMatch);
                REQUIRE(maybe.has_value());
                w = *maybe;
            }
        }

        // 2. Vertical wheel scrolling inside scrollable windows (e.g. bottom of Lumen GI Controls)
        if (!w.isTitleBarLayer && w.windowInnerClipRect.GetHeight() > 16.0f) {
            for (int attempt = 0; attempt < 32; ++attempt) {
                const float cy = w.rectNav.GetCenter().y;
                const float minY = w.windowInnerClipRect.Min.y + 6.0f;
                const float maxY = w.windowInnerClipRect.Max.y - 6.0f;
                if (cy >= minY && cy <= maxY) {
                    break;
                }
                const ImVec2 scrollPt = w.windowInnerClipRect.GetCenter();
                moveCursor(scrollPt.x, scrollPt.y, 1, dt);
                const double wheelY = (cy > maxY) ? -2.5 : +2.5;
                m_app.simulateScroll(0.0, wheelY);
                step(2, dt);

                maybe = findWidget(windowName, labelOrSubstring, occurrence, allowRootWindowMatch);
                REQUIRE(maybe.has_value());
                w = *maybe;
            }
        }

        return w;
    }

    RecordedWidget clickWidget(const std::string& windowName,
                               const std::string& labelOrSubstring,
                               int occurrence = 0,
                               bool allowRootWindowMatch = false,
                               float dt = 1.0f / 60.0f) {
        const RecordedWidget w =
            ensureWidgetVisible(windowName, labelOrSubstring, occurrence, allowRootWindowMatch, dt);
        const ImVec2 pt = w.safeClickCenter();
        clickAt(pt.x, pt.y, 0, dt);
        recordWidgetClick(w, windowName, labelOrSubstring);
        return w;
    }

    RecordedWidget doubleClickWidget(const std::string& windowName,
                                     const std::string& labelOrSubstring,
                                     int occurrence = 0,
                                     bool allowRootWindowMatch = false,
                                     float dt = 1.0f / 60.0f) {
        const RecordedWidget w =
            ensureWidgetVisible(windowName, labelOrSubstring, occurrence, allowRootWindowMatch, dt);
        const ImVec2 pt = w.safeClickCenter();
        doubleClickAt(pt.x, pt.y, dt);
        recordWidgetClick(w, windowName, labelOrSubstring);
        return w;
    }

    RecordedWidget clickSelectable(const std::string& windowName,
                                   const std::string& labelOrSubstring,
                                   int occurrence = 0,
                                   bool allowRootWindowMatch = true,
                                   float dt = 1.0f / 60.0f) {
        const RecordedWidget w =
            ensureWidgetVisible(windowName, labelOrSubstring, occurrence, allowRootWindowMatch, dt);
        const ImVec2 pt = w.safeClickCenter();
        clickAt(pt.x, pt.y, 0, dt);
        const std::string winName = canonicalWindowName(w, windowName);
        const std::string lbl = canonicalLabel(w, labelOrSubstring);
        GuiCoverageLedger::instance().recordWindow(winName);
        if (w.windowName.find("RecentFiles") != std::string::npos) {
            GuiCoverageLedger::instance().recordSelectable(winName, "RecentFiles::" + lbl);
        } else {
            GuiCoverageLedger::instance().recordSelectable(winName, lbl);
        }
        return w;
    }

    /**
     * @brief Click specifically on the disclosure arrow of an OpenOnArrow TreeNodeEx.
     */
    RecordedWidget clickTreeArrow(const std::string& windowName,
                                  const std::string& labelOrSubstring,
                                  int occurrence = 0,
                                  float dt = 1.0f / 60.0f) {
        const RecordedWidget w = ensureWidgetVisible(windowName, labelOrSubstring, occurrence, true, dt);
        const ImGuiStyle& style = ImGui::GetStyle();
        const float arrowSpan = ImGui::GetFontSize() + style.FramePadding.x * 2.0f;
        const float arrowX = w.rectNav.Min.x + arrowSpan * 0.5f;
        const float cy = std::clamp(w.rectNav.GetCenter().y,
                                    w.windowInnerClipRect.Min.y + 4.0f,
                                    w.windowInnerClipRect.Max.y - 4.0f);
        clickAt(arrowX, cy, 0, dt);
        const std::string winName = canonicalWindowName(w, windowName);
        GuiCoverageLedger::instance().recordWindow(winName);
        GuiCoverageLedger::instance().recordTreeNode(winName, canonicalLabel(w, labelOrSubstring));
        return w;
    }

    /**
     * @brief Click specifically on the label region (to the right of the arrow) of a TreeNodeEx.
     */
    RecordedWidget clickTreeLabel(const std::string& windowName,
                                  const std::string& labelOrSubstring,
                                  int occurrence = 0,
                                  float dt = 1.0f / 60.0f) {
        return clickTreeLabelWithMods(windowName, labelOrSubstring, 0, occurrence, dt);
    }

    RecordedWidget clickTreeLabelWithMods(const std::string& windowName,
                                          const std::string& labelOrSubstring,
                                          int mods,
                                          int occurrence = 0,
                                          float dt = 1.0f / 60.0f) {
        const RecordedWidget w = ensureWidgetVisible(windowName, labelOrSubstring, occurrence, true, dt);
        const ImGuiStyle& style = ImGui::GetStyle();
        const float arrowSpan = ImGui::GetFontSize() + style.FramePadding.x * 2.0f;
        const float maxX = std::min(w.rectNav.Max.x, w.windowInnerClipRect.Max.x) - 6.0f;
        const float labelX = std::clamp(w.rectNav.Min.x + arrowSpan + 18.0f,
                                        w.rectNav.Min.x + arrowSpan + 4.0f,
                                        std::max(w.rectNav.Min.x + arrowSpan + 4.0f, maxX));
        const float cy = std::clamp(w.rectNav.GetCenter().y,
                                    w.windowInnerClipRect.Min.y + 4.0f,
                                    w.windowInnerClipRect.Max.y - 4.0f);
        clickAt(labelX, cy, mods, dt);
        const std::string winName = canonicalWindowName(w, windowName);
        GuiCoverageLedger::instance().recordWindow(winName);
        GuiCoverageLedger::instance().recordTreeNode(winName, canonicalLabel(w, labelOrSubstring));
        return w;
    }

    /**
     * @brief Project a 3D world-space position into GLFW logical window coordinates (pixels).
     * @return true if the point lies in front of the camera and inside the window bounds.
     */
    [[nodiscard]] bool projectWorldToScreen(const glm::vec3& worldPos,
                                            float& outX,
                                            float& outY) const {
        const Camera* cam = m_app.getCamera();
        const Renderer* ren = m_app.getRenderer();
        if (!cam || !ren) {
            return false;
        }
        int winW = 0;
        int winH = 0;
        if (GLFWwindow* win = m_app.getWindow()) {
            glfwGetWindowSize(win, &winW, &winH);
        }
        if (winW <= 0 || winH <= 0) {
            winW = std::max(1, m_app.getWindowWidth());
            winH = std::max(1, m_app.getWindowHeight());
        }
        const float aspect = static_cast<float>(winW) / static_cast<float>(winH);
        const glm::mat4 view = cam->getViewMatrix();
        const glm::mat4 proj = cam->getProjectionMatrix(
            aspect, ren->getCameraFovY(), ren->getCameraNearClip(), ren->getCameraFarClip());
        const glm::vec4 clip = proj * view * glm::vec4(worldPos, 1.0f);
        if (clip.w <= 1e-5f) {
            return false;
        }
        const glm::vec3 ndc = glm::vec3(clip) / clip.w;
        if (ndc.z < 0.0f || ndc.z > 1.0f) {
            return false;
        }
        const float normU = (ndc.x + 1.0f) * 0.5f;
        const float normV = (ndc.y + 1.0f) * 0.5f;
        if (normU < 0.0f || normU > 1.0f || normV < 0.0f || normV > 1.0f) {
            return false;
        }
        outX = normU * static_cast<float>(winW);
        outY = normV * static_cast<float>(winH);
        return true;
    }

    /**
     * @brief Perform a real viewport LMB click (with optional Shift/Ctrl mods) and step frames
     *        so async GPU picking resolves cleanly.
     */
    void clickViewportAt(float x,
                         float y,
                         int mods = 0,
                         int resolveFrames = 4,
                         float dt = 1.0f / 60.0f) {
        clickAt(x, y, mods, dt);
        if (resolveFrames > 0) {
            step(resolveFrames, dt);
        }
    }

    /**
     * @brief Perform a real viewport LMB marquee drag, verifying active rubber-band state mid-drag,
     *        and step frames after release so async GPU marquee pick resolves cleanly.
     */
    void marqueeViewportDrag(float x0,
                             float y0,
                             float x1,
                             float y1,
                             int mods = 0,
                             int steps = 6,
                             int resolveFrames = 4,
                             float dt = 1.0f / 60.0f) {
        m_app.simulateCursorPos(static_cast<double>(x0), static_cast<double>(y0));
        step(1, dt);
        m_app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, mods);
        step(1, dt);
        const int clampedSteps = std::max(2, steps);
        for (int i = 1; i <= clampedSteps; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(clampedSteps);
            m_app.simulateCursorPos(static_cast<double>(x0 + (x1 - x0) * t),
                                    static_cast<double>(y0 + (y1 - y0) * t));
            step(1, dt);
        }
        REQUIRE(m_app.isMarqueeActive());
        REQUIRE(m_app.getActiveDragMode() == ViewportDragMode::Marquee);
        m_app.simulateMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
        REQUIRE_FALSE(m_app.isMarqueeActive());
        REQUIRE(m_app.getActiveDragMode() == ViewportDragMode::None);
        if (resolveFrames > 0) {
            step(resolveFrames, dt);
        }
    }

    RecordedWidget doubleClickTreeLabel(const std::string& windowName,
                                        const std::string& labelOrSubstring,
                                        int occurrence = 0,
                                        float dt = 1.0f / 60.0f) {
        const RecordedWidget w = ensureWidgetVisible(windowName, labelOrSubstring, occurrence, true, dt);
        const ImGuiStyle& style = ImGui::GetStyle();
        const float arrowSpan = ImGui::GetFontSize() + style.FramePadding.x * 2.0f;
        const float maxX = std::min(w.rectNav.Max.x, w.windowInnerClipRect.Max.x) - 6.0f;
        const float labelX = std::clamp(w.rectNav.Min.x + arrowSpan + 18.0f,
                                        w.rectNav.Min.x + arrowSpan + 4.0f,
                                        std::max(w.rectNav.Min.x + arrowSpan + 4.0f, maxX));
        const float cy = std::clamp(w.rectNav.GetCenter().y,
                                    w.windowInnerClipRect.Min.y + 4.0f,
                                    w.windowInnerClipRect.Max.y - 4.0f);
        doubleClickAt(labelX, cy, dt);
        const std::string winName = canonicalWindowName(w, windowName);
        GuiCoverageLedger::instance().recordWindow(winName);
        GuiCoverageLedger::instance().recordTreeNode(winName, canonicalLabel(w, labelOrSubstring));
        return w;
    }

    /**
     * @brief Click the "##vis" visibility checkbox paired with a Scene Outliner node.
     */
    void clickOutlinerVisibilityCheckbox(const std::string& primLabel, float dt = 1.0f / 60.0f) {
        // First scroll the node row into view cleanly.
        ensureWidgetVisible("Scene Outliner", primLabel, 0, true, dt);
        const auto vis = m_tracker.findOutlinerVisCheckbox(primLabel);
        REQUIRE(vis.has_value());
        const ImVec2 pt = vis->safeClickCenter();
        clickAt(pt.x, pt.y, 0, dt);
        GuiCoverageLedger::instance().recordWindow("Scene Outliner");
        GuiCoverageLedger::instance().recordCheckbox("Scene Outliner", "##vis");
    }

    /**
     * @brief Drag a SliderFloat / SliderInt grab bar to normalized position t01 in [0, 1].
     */
    void dragSliderToNormalized(const std::string& windowName,
                                const std::string& label,
                                float t01,
                                int steps = 5,
                                float dt = 1.0f / 60.0f) {
        const RecordedWidget w = ensureWidgetVisible(windowName, label, 0, false, dt);
        const float clampedT = std::clamp(t01, 0.0f, 1.0f);
        const float pad = 8.0f;
        const float usableW = std::max(2.0f, w.rectNav.GetWidth() - 2.0f * pad);
        const float startX = w.rectNav.GetCenter().x;
        const float targetX = w.rectNav.Min.x + pad + clampedT * usableW;
        const float y = w.safeClickCenter().y;
        dragMouse(GLFW_MOUSE_BUTTON_LEFT, 0, startX, y, targetX - startX, 0.0f, steps, dt);
        const std::string winName = canonicalWindowName(w, windowName);
        GuiCoverageLedger::instance().recordWindow(winName);
        GuiCoverageLedger::instance().recordSlider(winName, canonicalLabel(w, label));
    }

    /**
     * @brief Set a Slider* or DragFloat numerically via real Ctrl+Click -> Ctrl+A -> text -> Enter.
     */
    void setSliderByCtrlClick(const std::string& windowName,
                              const std::string& label,
                              const std::string& numericText,
                              float dt = 1.0f / 60.0f) {
        const RecordedWidget w = ensureWidgetVisible(windowName, label, 0, false, dt);
        const ImVec2 pt = w.safeClickCenter();
        clickAt(pt.x, pt.y, GLFW_MOD_CONTROL, dt);
        REQUIRE(ImGui::GetIO().WantTextInput);
        pressKey(GLFW_KEY_A, GLFW_MOD_CONTROL, dt);
        pressKey(GLFW_KEY_BACKSPACE, 0, dt);
        m_app.simulateTextInput(numericText);
        step(1, dt);
        pressKey(GLFW_KEY_ENTER, 0, dt);
        step(1, dt);
        const std::string winName = canonicalWindowName(w, windowName);
        GuiCoverageLedger::instance().recordWindow(winName);
        GuiCoverageLedger::instance().recordSlider(winName, canonicalLabel(w, label));
    }

    /**
     * @brief Drag a DragFloat horizontally by pixelDx across steps frames.
     */
    void dragFloatHorizontal(const std::string& windowName,
                             const std::string& label,
                             float pixelDx,
                             int steps = 8,
                             float dt = 1.0f / 60.0f) {
        const RecordedWidget w = ensureWidgetVisible(windowName, label, 0, false, dt);
        const ImVec2 pt = w.safeClickCenter();
        dragMouse(GLFW_MOUSE_BUTTON_LEFT, 0, pt.x, pt.y, pixelDx, 0.0f, steps, dt);
        const std::string winName = canonicalWindowName(w, windowName);
        GuiCoverageLedger::instance().recordWindow(winName);
        GuiCoverageLedger::instance().recordSlider(winName, canonicalLabel(w, label));
    }

    /**
     * @brief Open a Combo dropdown via real click, locate itemLabel in its popup, and click it.
     */
    void selectComboItem(const std::string& windowName,
                         const std::string& comboLabel,
                         const std::string& itemLabel,
                         float dt = 1.0f / 60.0f) {
        const auto popupsBefore = collectActivePopups();
        const RecordedWidget comboWidget = ensureWidgetVisible(windowName, comboLabel, 0, false, dt);
        const ImVec2 comboPt = comboWidget.safeClickCenter();
        clickAt(comboPt.x, comboPt.y, 0, dt);
        ImGuiWindow* comboPopup = findNewPopup(popupsBefore);
        // Brand-new AlwaysAutoResize combo popups set Hidden=true on their first sizing frame.
        for (int wait = 0; wait < 3 && comboPopup == nullptr; ++wait) {
            step(1, dt);
            comboPopup = findNewPopup(popupsBefore);
        }
        REQUIRE(comboPopup != nullptr);
        REQUIRE(comboPopup->Active);

        const auto item = findWidget(comboPopup->Name, itemLabel, 0, false);
        REQUIRE(item.has_value());
        const ImVec2 pt = item->safeClickCenter();
        clickAt(pt.x, pt.y, 0, dt);
        step(1, dt);
        REQUIRE_FALSE(ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId));

        const std::string winName = canonicalWindowName(comboWidget, windowName);
        GuiCoverageLedger::instance().recordWindow(winName);
        GuiCoverageLedger::instance().recordCombo(winName, comboLabel);
        GuiCoverageLedger::instance().recordSelectable(winName, comboLabel + "::" + itemLabel);
    }

    /**
     * @brief Navigate a Main Menu Bar -> Submenu... -> Leaf path via real clicks and hover cascades.
     */
    void openMenuPath(const std::vector<std::string>& path,
                      bool closeMenuAfter = true,
                      float dt = 1.0f / 60.0f,
                      bool recordLeafAsMenuItem = true) {
        REQUIRE(path.size() >= 2u);
        dismissAllPopups(dt);

        // 1. Click top-level menu in ##MainMenuBar
        const auto beforeTop = collectActivePopups();
        const auto topItem = findWidget("##MainMenuBar", path[0], 0, false);
        REQUIRE(topItem.has_value());
        const ImVec2 topPt = topItem->safeClickCenter();
        clickAt(topPt.x, topPt.y, 0, dt);
        ImGuiWindow* currentPopup = findNewPopup(beforeTop);
        for (int wait = 0; wait < 3 && currentPopup == nullptr; ++wait) {
            step(1, dt);
            currentPopup = findNewPopup(beforeTop);
        }
        REQUIRE(currentPopup != nullptr);

        std::string menuPrefix = path[0];
        GuiCoverageLedger::instance().recordMenu(menuPrefix);

        // 2. Hover through intermediate submenus
        for (size_t i = 1; i + 1 < path.size(); ++i) {
            const auto beforeSub = collectActivePopups();
            const auto subItem = findWidget(currentPopup->Name, path[i], 0, false);
            REQUIRE(subItem.has_value());
            const ImVec2 subPt = subItem->safeClickCenter();
            moveCursor(subPt.x, subPt.y, 3, dt);
            ImGuiWindow* nextPopup = findNewPopup(beforeSub);
            if (!nextPopup) {
                clickAt(subPt.x, subPt.y, 0, dt);
                step(1, dt);
                nextPopup = findNewPopup(beforeSub);
            }
            REQUIRE(nextPopup != nullptr);
            currentPopup = nextPopup;
            menuPrefix += " > " + path[i];
            GuiCoverageLedger::instance().recordMenu(menuPrefix);
        }

        // 3. Click leaf item
        const auto leaf = findWidget(currentPopup->Name, path.back(), 0, false);
        REQUIRE(leaf.has_value());
        const ImVec2 leafPt = leaf->safeClickCenter();
        clickAt(leafPt.x, leafPt.y, 0, dt);
        if (recordLeafAsMenuItem) {
            GuiCoverageLedger::instance().recordMenuItem(menuPrefix + " > " + path.back());
        }
        if (closeMenuAfter && m_app.isRunning() && ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
            dismissAllPopups(dt);
        }
    }

    void clickViewCheckbox(const std::string& label, float dt = 1.0f / 60.0f) {
        openMenuPath({"View", label}, /*closeMenuAfter=*/true, dt, /*recordLeafAsMenuItem=*/false);
        GuiCoverageLedger::instance().recordCheckbox("View", label);
    }

    /**
     * @brief Click an InputText, select all, clear, type UTF-8 text via simulateTextInput, and optionally press Enter.
     */
    void typeIntoInputText(const std::string& windowName,
                           const std::string& inputLabel,
                           const std::string& text,
                           bool pressEnter = false,
                           bool allowRootWindowMatch = false,
                           float dt = 1.0f / 60.0f) {
        const RecordedWidget w =
            ensureWidgetVisible(windowName, inputLabel, 0, allowRootWindowMatch, dt);
        const ImVec2 pt = w.safeClickCenter();
        clickAt(pt.x, pt.y, 0, dt);
        REQUIRE(ImGui::GetIO().WantTextInput);
        pressKey(GLFW_KEY_A, GLFW_MOD_CONTROL, dt);
        pressKey(GLFW_KEY_BACKSPACE, 0, dt);
        if (!text.empty()) {
            m_app.simulateTextInput(text);
            step(1, dt);
        }
        if (pressEnter) {
            pressKey(GLFW_KEY_ENTER, 0, dt);
        }
        const std::string winName = canonicalWindowName(w, windowName);
        GuiCoverageLedger::instance().recordWindow(winName);
        GuiCoverageLedger::instance().recordTextInput(winName, canonicalLabel(w, inputLabel));
    }

    /**
     * @brief Close any floating window via its native Dear ImGui title-bar 'X' button ("#CLOSE").
     */
    void closeWindowViaTitleBarX(const std::string& windowName, float dt = 1.0f / 60.0f) {
        const RecordedWidget closeBtn = ensureWidgetVisible(windowName, "#CLOSE", 0, false, dt);
        const ImVec2 pt = closeBtn.rectNav.GetCenter();
        clickAt(pt.x, pt.y, 0, dt);
        step(1, dt);
        GuiCoverageLedger::instance().recordWindow(windowName);
        GuiCoverageLedger::instance().recordButton(windowName, "#CLOSE");
    }

    /**
     * @brief Drag a floating window by its native title bar rect.
     */
    void dragWindowTitleBar(const std::string& windowName,
                            float dx,
                            float dy,
                            int steps = 6,
                            float dt = 1.0f / 60.0f) {
        ImGuiWindow* win = ImGui::FindWindowByName(windowName.c_str());
        REQUIRE(win != nullptr);
        const ImRect tb = win->TitleBarRect();
        const float grabX = tb.Min.x + std::min(56.0f, tb.GetWidth() * 0.45f);
        const float grabY = tb.GetCenter().y;
        dragMouse(GLFW_MOUSE_BUTTON_LEFT, 0, grabX, grabY, dx, dy, steps, dt);
        GuiCoverageLedger::instance().recordWindow(windowName);
    }

    /**
     * @brief Assert that no two active windows in windowNames overlap in screen space.
     */
    static void requireNoWindowOverlap(const std::vector<std::string>& windowNames) {
        std::vector<std::pair<std::string, ImRect>> rects;
        rects.reserve(windowNames.size());
        for (const auto& name : windowNames) {
            ImGuiWindow* win = ImGui::FindWindowByName(name.c_str());
            REQUIRE(win != nullptr);
            REQUIRE(win->Active);
            GuiCoverageLedger::instance().recordWindow(name);
            rects.emplace_back(name, win->Rect());
        }
        for (size_t i = 0; i < rects.size(); ++i) {
            for (size_t j = i + 1; j < rects.size(); ++j) {
                const ImRect& a = rects[i].second;
                const ImRect& b = rects[j].second;
                const bool overlaps = a.Min.x < b.Max.x && a.Max.x > b.Min.x &&
                                      a.Min.y < b.Max.y && a.Max.y > b.Min.y;
                INFO("Window '" << rects[i].first << "' (" << a.Min.x << "," << a.Min.y << ")-("
                                << a.Max.x << "," << a.Max.y << ") vs '" << rects[j].first << "' ("
                                << b.Min.x << "," << b.Min.y << ")-(" << b.Max.x << "," << b.Max.y << ")");
                REQUIRE_FALSE(overlaps);
            }
        }
    }

private:
    static std::string canonicalWindowName(const RecordedWidget& w, const std::string& fallback) {
        if (!w.rootWindowName.empty() && !w.rootWindowName.starts_with("##")) {
            return w.rootWindowName;
        }
        if (!w.windowName.empty() && !w.windowName.starts_with("##")) {
            return w.windowName;
        }
        return fallback;
    }

    static std::string canonicalLabel(const RecordedWidget& w, const std::string& fallback) {
        return !w.label.empty() ? w.label : fallback;
    }

    static void recordWidgetClick(const RecordedWidget& w,
                                  const std::string& windowName,
                                  const std::string& labelFallback) {
        const std::string winName = canonicalWindowName(w, windowName);
        const std::string lbl = canonicalLabel(w, labelFallback);
        auto& ledger = GuiCoverageLedger::instance();
        ledger.recordWindow(winName);
        if ((w.statusFlags & ImGuiItemStatusFlags_Checkable) != 0) {
            ledger.recordCheckbox(winName, lbl);
        } else if ((w.statusFlags & ImGuiItemStatusFlags_Inputable) != 0) {
            ledger.recordTextInput(winName, lbl);
        } else if (w.windowName.find("RecentFiles") != std::string::npos) {
            ledger.recordSelectable(winName, "RecentFiles::" + lbl);
        } else {
            ledger.recordButton(winName, lbl);
        }
    }

    Application& m_app;
    WidgetRectTracker m_tracker;
};

} // namespace usd_vk::gui_test
