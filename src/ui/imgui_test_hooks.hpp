#pragma once

#include <imgui.h>
#include <imgui_internal.h>

namespace usd_vk {

/**
 * @brief Optional widget-rect recorder attached to ::ImGuiContext::TestEngine during GUI tests.
 *
 * When IMGUI_ENABLE_TEST_ENGINE is defined (test builds), Dear ImGui invokes the four
 * ImGuiTestEngineHook_* / ImGuiTestEngine_* extern entrypoints only when
 * `ctx->TestEngineHookItems` is true. Production runs leave `ctx->TestEngine == nullptr`
 * and `ctx->TestEngineHookItems == false`, incurring zero per-widget overhead.
 */
class IImGuiWidgetRecorder {
public:
    IImGuiWidgetRecorder() = default;
    virtual ~IImGuiWidgetRecorder() = default;

    IImGuiWidgetRecorder(const IImGuiWidgetRecorder&) = delete;
    IImGuiWidgetRecorder& operator=(const IImGuiWidgetRecorder&) = delete;
    IImGuiWidgetRecorder(IImGuiWidgetRecorder&&) = delete;
    IImGuiWidgetRecorder& operator=(IImGuiWidgetRecorder&&) = delete;

    virtual void onItemAdd(::ImGuiContext* ctx,
                           ImGuiID id,
                           const ImRect& bb,
                           const ImGuiLastItemData* itemData) = 0;

    virtual void onItemInfo(::ImGuiContext* ctx,
                            ImGuiID id,
                            const char* label,
                            ImGuiItemStatusFlags flags) = 0;

    virtual void onLog(::ImGuiContext* ctx, const char* message) {
        (void)ctx;
        (void)message;
    }

    virtual const char* findItemDebugLabel(::ImGuiContext* ctx, ImGuiID id) {
        (void)ctx;
        (void)id;
        return nullptr;
    }
};

} // namespace usd_vk
