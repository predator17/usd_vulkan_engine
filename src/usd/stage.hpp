#pragma once

#include <glm/glm.hpp>
#include <pxr/usd/usd/stage.h>

#include <memory>
#include <string>
#include <vector>

namespace usd_vk {

/**
 * @brief OpenUSD v26.11.1 Stage wrapper with payload, variant, and stage-metrics control.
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
    bool load(const std::string& path, bool loadPayloads = true);

    /**
     * @brief Close and release the currently loaded USD stage.
     */
    void unload();

    bool isValid() const { return m_valid; }

    // Path accessors (both getPath and getFilePath retained for compatibility)
    std::string getPath() const { return m_path; }
    std::string getFilePath() const { return m_path; }

    /**
     * @brief Root prim path: defaultPrim if authored, else first root child, else empty.
     */
    std::string getRootPrimPath() const;

    // Stage timing metadata
    double getStartTimeCode() const;
    double getEndTimeCode() const;
    double getTimeCodesPerSecond() const;
    double getFramesPerSecond() const;

    // Stage spatial metrics
    double getMetersPerUnit() const;
    bool hasAuthoredMetersPerUnit() const;
    std::string getUpAxis() const;

    /**
     * @brief Canonical root conversion matrix mapping stage coordinates into right-handed Y-up meters.
     *
     * Applies metersPerUnit scaling and a -90 deg X rotation when stage upAxis is "Z".
     */
    glm::mat4 getStageRootTransform() const;

    // Payload control
    bool loadPayloads();
    bool unloadPayloads();
    bool arePayloadsLoaded() const { return m_payloadsLoaded; }

    // Variant control
    bool setVariantSelection(const std::string& primPath,
                             const std::string& variantSet,
                             const std::string& variantName);
    std::string getVariantSelection(const std::string& primPath,
                                    const std::string& variantSet) const;
    std::vector<std::string> getVariantSetNames(const std::string& primPath) const;
    std::vector<std::string> getVariantNames(const std::string& primPath,
                                             const std::string& variantSet) const;

    /**
     * @brief Access the underlying pxr::UsdStageRefPtr (null if not valid).
     */
    pxr::UsdStageRefPtr getRawStage() const;

private:
    class Impl;
    std::unique_ptr<Impl> m_impl;
    std::string m_path;
    bool m_valid = false;
    bool m_payloadsLoaded = false;
};

} // namespace usd_vk
