#include "ui/imgui_test_hooks.hpp"

#ifdef IMGUI_ENABLE_TEST_ENGINE

#include <array>
#include <cstdarg>
#include <cstdio>

void ImGuiTestEngineHook_ItemAdd(ImGuiContext* ctx,
                                 ImGuiID id,
                                 const ImRect& bb,
                                 const ImGuiLastItemData* item_data) {
    if (ctx && ctx->TestEngine) {
        static_cast<usd_vk::IImGuiWidgetRecorder*>(ctx->TestEngine)
            ->onItemAdd(ctx, id, bb, item_data);
    }
}

void ImGuiTestEngineHook_ItemInfo(ImGuiContext* ctx,
                                  ImGuiID id,
                                  const char* label,
                                  ImGuiItemStatusFlags flags) {
    if (ctx && ctx->TestEngine) {
        static_cast<usd_vk::IImGuiWidgetRecorder*>(ctx->TestEngine)
            ->onItemInfo(ctx, id, label, flags);
    }
}

// NOLINTNEXTLINE(modernize-avoid-variadic-functions) -- Dear ImGui extern hook ABI signature
void ImGuiTestEngineHook_Log(ImGuiContext* ctx, const char* fmt, ...) {
    if (!ctx || !ctx->TestEngine || !fmt) {
        return;
    }
    std::array<char, 1024> buffer{};
    va_list args;
    va_start(args, fmt);
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
#endif
    std::vsnprintf(buffer.data(), buffer.size(), fmt, args);
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
    va_end(args);
    static_cast<usd_vk::IImGuiWidgetRecorder*>(ctx->TestEngine)->onLog(ctx, buffer.data());
}

const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext* ctx, ImGuiID id) {
    if (ctx && ctx->TestEngine) {
        return static_cast<usd_vk::IImGuiWidgetRecorder*>(ctx->TestEngine)
            ->findItemDebugLabel(ctx, id);
    }
    return nullptr;
}

#endif // IMGUI_ENABLE_TEST_ENGINE
