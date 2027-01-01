#pragma once

#include <vulkan/vulkan.hpp>

#include <cstdint>

namespace usd_vk {

class VulkanContext;

/**
 * @brief 2028 Zero-Cost Architecture Socket for Online / Neural Radiance Caching.
 *
 * Explicitly keeps persistent multi-frame neural radiance caches (`PersistentNRC`,
 * e.g. `VK_EXT_cooperative_vector` v1 RTX NRC) distinct from single-frame, history-free
 * online caches (`SingleFrameORCA`, SIGGRAPH 2026 EA SEED ORCA). Both MUST hard-disable
 * when the progressive Path Tracer is paused so stationary convergence stays 100% unbiased.
 *
 * Ships with `NullRadianceCache` (0 bytes VRAM, 0 GPU dispatches) in Issue #36.
 */
enum class RadianceCacheKind : uint8_t { None = 0, PersistentNRC = 1, SingleFrameORCA = 2 };

class IRadianceCache {
public:
    virtual ~IRadianceCache() = default;

    [[nodiscard]] virtual RadianceCacheKind kind() const noexcept = 0;
    [[nodiscard]] virtual const char* name() const noexcept = 0;
    [[nodiscard]] virtual bool isEnabled() const noexcept = 0;
    virtual void setPaused(bool paused) noexcept = 0;
    virtual void reset() noexcept = 0;
    virtual void recordTrainAndUpdate(vk::CommandBuffer cmd, uint32_t frameIndex) = 0;
    virtual void cleanup(VulkanContext& context) = 0;
};

class NullRadianceCache final : public IRadianceCache {
public:
    [[nodiscard]] RadianceCacheKind kind() const noexcept override { return RadianceCacheKind::None; }
    [[nodiscard]] const char* name() const noexcept override { return "None"; }
    [[nodiscard]] bool isEnabled() const noexcept override { return false; }
    void setPaused(bool) noexcept override {}
    void reset() noexcept override {}
    void recordTrainAndUpdate(vk::CommandBuffer, uint32_t) override {}
    void cleanup(VulkanContext&) override {}
};

} // namespace usd_vk
