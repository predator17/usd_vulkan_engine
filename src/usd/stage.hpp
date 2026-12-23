#pragma once

#include <glm/glm.hpp>

#include <memory>
#include <string>
#include <vector>

namespace usd_vk {

struct USDStageInternal;

/**
 * @brief OpenUSD v26.11.1 Stage wrapper with payload, variant, and stage-metrics control.
 *
 * Pure PIMPL public interface with zero `<pxr/...>` header leakage; internal OpenUSD
 * consumers retrieve the underlying `pxr::UsdStageRefPtr` via `usd/stage_internal.hpp`.
 */
class USDStage {
public:
    USDStage();
    ~USDStage();

    USDStage(const USDStage&) = delete;
    USDStage& operator=(const USDStage&) = delete;
    USDStage(USDStage&& other) noexcept;
    USDStage& operator=(USDStage&& other) noexcept;

    /**
     * @brief Open a USD stage (.usda/.usdc/.usd/.usdz).
     * @param path Filesystem path to the USD file.
     * @param loadPayloads Whether to load payloads immediately (LoadAll vs LoadNone).
     * @return true if a valid USD stage was opened, false otherwise.
     */
    [[nodiscard]] bool load(const std::string& path, bool loadPayloads = true);

    /**
     * @brief Close and release the currently loaded USD stage.
     */
    void unload();

    [[nodiscard]] bool isValid() const noexcept { return m_valid; }

    // Path accessors (both getPath and getFilePath retained for compatibility)
    [[nodiscard]] std::string getPath() const { return m_path; }
    [[nodiscard]] std::string getFilePath() const { return m_path; }

    /**
     * @brief Root prim path: defaultPrim if authored, else first root child, else empty.
     */
    [[nodiscard]] std::string getRootPrimPath() const;

    // Stage timing metadata
    [[nodiscard]] double getStartTimeCode() const;
    [[nodiscard]] double getEndTimeCode() const;
    [[nodiscard]] double getTimeCodesPerSecond() const;
    [[nodiscard]] double getFramesPerSecond() const;

    // Stage spatial metrics
    [[nodiscard]] double getMetersPerUnit() const;
    [[nodiscard]] bool hasAuthoredMetersPerUnit() const;
    [[nodiscard]] std::string getUpAxis() const;

    /**
     * @brief Canonical root conversion matrix mapping stage coordinates into right-handed Y-up meters.
     *
     * Applies metersPerUnit scaling and a -90 deg X rotation when stage upAxis is "Z".
     */
    [[nodiscard]] glm::mat4 getStageRootTransform() const;

    // Payload control
    [[nodiscard]] bool loadPayloads();
    [[nodiscard]] bool unloadPayloads();
    [[nodiscard]] bool arePayloadsLoaded() const noexcept { return m_payloadsLoaded; }

    // Variant control
    [[nodiscard]] bool setVariantSelection(const std::string& primPath,
                                           const std::string& variantSet,
                                           const std::string& variantName);
    [[nodiscard]] std::string getVariantSelection(const std::string& primPath,
                                                  const std::string& variantSet) const;
    [[nodiscard]] std::vector<std::string> getVariantSetNames(const std::string& primPath) const;
    [[nodiscard]] std::vector<std::string> getVariantNames(const std::string& primPath,
                                                           const std::string& variantSet) const;

private:
    friend struct USDStageInternal;

    class Impl;
    std::unique_ptr<Impl> m_impl;
    std::string m_path;
    bool m_valid = false;
    bool m_payloadsLoaded = false;
};

} // namespace usd_vk
