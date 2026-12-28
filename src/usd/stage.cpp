#include "stage.hpp"
#include "stage_internal.hpp"

#include "core/logger.hpp"
#include "core/path_utils.hpp"

#include <glm/gtc/matrix_transform.hpp>
#include <pxr/base/plug/registry.h>
#include <pxr/base/tf/errorMark.h>
#include <pxr/base/tf/token.h>
#include <pxr/usd/sdf/path.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/variantSets.h>
#include <pxr/usd/usdGeom/metrics.h>
#include <pxr/usd/usdGeom/tokens.h>

#include <filesystem>
#include <mutex>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

namespace usd_vk {

namespace {

void ensureUsdPluginsRegistered() {
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        auto& registry = pxr::PlugRegistry::GetInstance();
        if (registry.GetPluginWithName("sdf") && registry.GetPluginWithName("usdMtlx")) {
            return;
        }

        namespace fs = std::filesystem;
        std::vector<std::string> pluginDirs;
        std::unordered_set<std::string> seen;

        auto addIfPlugInfoDir = [&](const fs::path& dir) {
            if (dir.empty()) {
                return;
            }
            std::error_code ec;
            if (!fs::exists(dir / "plugInfo.json", ec) || ec) {
                return;
            }
            const fs::path canonical = fs::weakly_canonical(dir, ec);
            const std::string normalized = (ec ? dir : canonical).string();
            if (seen.insert(normalized).second) {
                pluginDirs.push_back(normalized);
            }
        };

        if (const fs::path exeDir = getExecutableDirectory(); !exeDir.empty()) {
            addIfPlugInfoDir(exeDir / "usd");
        }
        if (pluginDirs.empty()) {
#ifdef USD_VK_PLUGIN_DIR
            addIfPlugInfoDir(fs::path(USD_VK_PLUGIN_DIR));
#endif
#ifdef USD_VK_USD_ROOT
            addIfPlugInfoDir(fs::path(USD_VK_USD_ROOT) / "lib" / "usd");
#endif
            auto searchAncestors = [&](fs::path start) {
                for (int depth = 0; depth < 7 && !start.empty(); ++depth) {
                    addIfPlugInfoDir(start / "usd");
                    addIfPlugInfoDir(start / "third_party" / "openusd" / "install" / "26.11.1" / "lib" / "usd");
                    addIfPlugInfoDir(start / "OpenUSD" / "install" / "26.11.1" / "lib" / "usd");
                    const fs::path parent = start.parent_path();
                    if (parent == start) {
                        break;
                    }
                    start = parent;
                }
            };

            if (const fs::path exeDir = getExecutableDirectory(); !exeDir.empty()) {
                searchAncestors(exeDir);
            }
            std::error_code cwdEc;
            if (const fs::path cwd = fs::current_path(cwdEc); !cwdEc && !cwd.empty()) {
                searchAncestors(cwd);
            }
        }
#ifdef USD_VK_USD_ROOT
        addIfPlugInfoDir(fs::path(USD_VK_USD_ROOT) / "plugin" / "usd");
#endif

        if (!pluginDirs.empty()) {
            (void)registry.RegisterPlugins(pluginDirs);
        }
    });
}

} // namespace

class USDStage::Impl {
public:
    pxr::UsdStageRefPtr stage;
};

USDStage::USDStage() : m_impl(std::make_unique<Impl>()) {
    ensureUsdPluginsRegistered();
}

USDStage::~USDStage() = default;

USDStage::USDStage(USDStage&& other) noexcept
    : m_impl(std::move(other.m_impl)), m_path(std::move(other.m_path)), m_valid(std::exchange(other.m_valid, false)),
      m_payloadsLoaded(std::exchange(other.m_payloadsLoaded, false)) {}

USDStage& USDStage::operator=(USDStage&& other) noexcept {
    if (this != &other) {
        m_impl = std::move(other.m_impl);
        m_path = std::move(other.m_path);
        m_valid = std::exchange(other.m_valid, false);
        m_payloadsLoaded = std::exchange(other.m_payloadsLoaded, false);
    }
    return *this;
}

bool USDStage::load(const std::string& path, bool loadPayloads) {
    ensureUsdPluginsRegistered();
    unload();

    if (path.empty()) {
        usd_vk::Logger::error("USDStage::load: Empty file path");
        return false;
    }

    std::error_code ec;
    const std::filesystem::path fsPath(path);
    if (!std::filesystem::exists(fsPath, ec) || !std::filesystem::is_regular_file(fsPath, ec)) {
        usd_vk::Logger::error("USDStage::load: File does not exist: {}", path);
        return false;
    }

    if (!m_impl) {
        m_impl = std::make_unique<Impl>();
    }

    const pxr::UsdStage::InitialLoadSet loadSet =
        loadPayloads ? pxr::UsdStage::InitialLoadSet::LoadAll : pxr::UsdStage::InitialLoadSet::LoadNone;

    pxr::TfErrorMark errorMark;
    pxr::UsdStageRefPtr opened = pxr::UsdStage::Open(path, loadSet);
    if (!opened) {
        if (!errorMark.IsClean()) {
            for (const auto& err : errorMark) {
                usd_vk::Logger::error("OpenUSD: {}", err.GetCommentary());
            }
            errorMark.Clear();
        }
        usd_vk::Logger::error("USDStage::load: Failed to open USD stage: {}", path);
        return false;
    }
    errorMark.Clear();

    m_impl->stage = std::move(opened);
    m_path = path;
    m_valid = true;
    m_payloadsLoaded = loadPayloads;

    usd_vk::Logger::info("USDStage: Loaded '{}' (root='{}', range=[{}, {}] @ {} fps, upAxis={}, mpu={}, payloads={})",
                         m_path, getRootPrimPath(), getStartTimeCode(), getEndTimeCode(), getTimeCodesPerSecond(),
                         getUpAxis(), getMetersPerUnit(), loadPayloads ? "loaded" : "unloaded");
    return true;
}

void USDStage::unload() {
    if (m_impl) {
        m_impl->stage.Reset();
    }
    m_path.clear();
    m_valid = false;
    m_payloadsLoaded = false;
}

std::string USDStage::getRootPrimPath() const {
    if (!m_valid || !m_impl || !m_impl->stage) {
        return {};
    }

    if (m_impl->stage->HasDefaultPrim()) {
        const pxr::UsdPrim defaultPrim = m_impl->stage->GetDefaultPrim();
        if (defaultPrim.IsValid()) {
            return defaultPrim.GetPath().GetString();
        }
    }

    const pxr::UsdPrim pseudoRoot = m_impl->stage->GetPseudoRoot();
    if (pseudoRoot.IsValid()) {
        for (const pxr::UsdPrim& child : pseudoRoot.GetChildren()) {
            if (child.IsValid()) {
                return child.GetPath().GetString();
            }
        }
    }

    return {};
}

double USDStage::getStartTimeCode() const {
    if (!m_valid || !m_impl || !m_impl->stage) {
        return 0.0;
    }
    return m_impl->stage->GetStartTimeCode();
}

double USDStage::getEndTimeCode() const {
    if (!m_valid || !m_impl || !m_impl->stage) {
        return 0.0;
    }
    return m_impl->stage->GetEndTimeCode();
}

double USDStage::getTimeCodesPerSecond() const {
    if (!m_valid || !m_impl || !m_impl->stage) {
        return 24.0;
    }
    const double tcps = m_impl->stage->GetTimeCodesPerSecond();
    return (tcps > 0.0) ? tcps : 24.0;
}

double USDStage::getFramesPerSecond() const {
    if (!m_valid || !m_impl || !m_impl->stage) {
        return 24.0;
    }
    const double fps = m_impl->stage->GetFramesPerSecond();
    return (fps > 0.0) ? fps : getTimeCodesPerSecond();
}

double USDStage::getMetersPerUnit() const {
    if (!m_valid || !m_impl || !m_impl->stage) {
        return 1.0;
    }
    const double mpu = pxr::UsdGeomGetStageMetersPerUnit(m_impl->stage);
    return (mpu > 0.0) ? mpu : 1.0;
}

bool USDStage::hasAuthoredMetersPerUnit() const {
    if (!m_valid || !m_impl || !m_impl->stage) {
        return false;
    }
    return pxr::UsdGeomStageHasAuthoredMetersPerUnit(m_impl->stage);
}

std::string USDStage::getUpAxis() const {
    if (!m_valid || !m_impl || !m_impl->stage) {
        return "Y";
    }
    const pxr::TfToken axis = pxr::UsdGeomGetStageUpAxis(m_impl->stage);
    return axis.IsEmpty() ? std::string("Y") : axis.GetString();
}

glm::mat4 USDStage::getStageRootTransform() const {
    if (!m_valid || !m_impl || !m_impl->stage) {
        return glm::mat4(1.0f);
    }

    // Apply metersPerUnit scale (per USD spec: authored value or 0.01 cm fallback)
    // and rotate -90 deg around X when stage upAxis is Z so +Z maps to +Y (right-handed).
    const float unitScale = static_cast<float>(getMetersPerUnit());
    glm::mat4 root(1.0f);

    if (pxr::UsdGeomGetStageUpAxis(m_impl->stage) == pxr::UsdGeomTokens->z) {
        root = glm::rotate(root, glm::radians(-90.0f), glm::vec3(1.0f, 0.0f, 0.0f));
    }

    if (unitScale != 1.0f) {
        root = glm::scale(root, glm::vec3(unitScale));
    }

    return root;
}

bool USDStage::loadPayloads() {
    if (!m_valid || !m_impl || !m_impl->stage) {
        return false;
    }
    m_impl->stage->Load();
    m_payloadsLoaded = true;
    return true;
}

bool USDStage::unloadPayloads() {
    if (!m_valid || !m_impl || !m_impl->stage) {
        return false;
    }
    m_impl->stage->Unload();
    m_payloadsLoaded = false;
    return true;
}

bool USDStage::setVariantSelection(const std::string& primPath, const std::string& variantSet,
                                   const std::string& variantName) {
    if (!m_valid || !m_impl || !m_impl->stage || primPath.empty() || variantSet.empty()) {
        return false;
    }

    const pxr::UsdPrim prim = m_impl->stage->GetPrimAtPath(pxr::SdfPath(primPath));
    if (!prim.IsValid()) {
        usd_vk::Logger::warn("USDStage::setVariantSelection: Invalid prim path '{}'", primPath);
        return false;
    }

    pxr::UsdVariantSets vsets = prim.GetVariantSets();
    if (!vsets.HasVariantSet(variantSet)) {
        usd_vk::Logger::warn("USDStage::setVariantSelection: Prim '{}' has no variantSet '{}'", primPath, variantSet);
        return false;
    }

    pxr::UsdVariantSet vset = vsets.GetVariantSet(variantSet);
    if (!variantName.empty()) {
        const std::vector<std::string> names = vset.GetVariantNames();
        bool found = false;
        for (const auto& n : names) {
            if (n == variantName) {
                found = true;
                break;
            }
        }
        if (!found) {
            usd_vk::Logger::warn("USDStage::setVariantSelection: Variant '{}' not found in '{}:{}'", variantName,
                                 primPath, variantSet);
            return false;
        }
    }

    return vset.SetVariantSelection(variantName);
}

std::string USDStage::getVariantSelection(const std::string& primPath, const std::string& variantSet) const {
    if (!m_valid || !m_impl || !m_impl->stage || primPath.empty() || variantSet.empty()) {
        return {};
    }

    const pxr::UsdPrim prim = m_impl->stage->GetPrimAtPath(pxr::SdfPath(primPath));
    if (!prim.IsValid()) {
        return {};
    }

    pxr::UsdVariantSets vsets = prim.GetVariantSets();
    if (!vsets.HasVariantSet(variantSet)) {
        return {};
    }

    return vsets.GetVariantSet(variantSet).GetVariantSelection();
}

std::vector<std::string> USDStage::getVariantSetNames(const std::string& primPath) const {
    std::vector<std::string> result;
    if (!m_valid || !m_impl || !m_impl->stage || primPath.empty()) {
        return result;
    }

    const pxr::UsdPrim prim = m_impl->stage->GetPrimAtPath(pxr::SdfPath(primPath));
    if (!prim.IsValid()) {
        return result;
    }

    prim.GetVariantSets().GetNames(&result);
    return result;
}

std::vector<std::string> USDStage::getVariantNames(const std::string& primPath, const std::string& variantSet) const {
    if (!m_valid || !m_impl || !m_impl->stage || primPath.empty() || variantSet.empty()) {
        return {};
    }

    const pxr::UsdPrim prim = m_impl->stage->GetPrimAtPath(pxr::SdfPath(primPath));
    if (!prim.IsValid()) {
        return {};
    }

    pxr::UsdVariantSets vsets = prim.GetVariantSets();
    if (!vsets.HasVariantSet(variantSet)) {
        return {};
    }

    return vsets.GetVariantSet(variantSet).GetVariantNames();
}

pxr::UsdStageRefPtr USDStageInternal::getRawStage(const USDStage& stage) {
    if (!stage.m_valid || !stage.m_impl) {
        return nullptr;
    }
    return stage.m_impl->stage;
}

} // namespace usd_vk
