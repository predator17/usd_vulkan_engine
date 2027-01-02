#include "scene.hpp"

#include "core/logger.hpp"
#include "usd/material_extractor.hpp"
#include "usd/mesh_extractor.hpp"
#include "usd/primvar_policy.hpp"
#include "usd/stage.hpp"
#include "usd/stage_internal.hpp"
#include "usd/volume_extractor.hpp"

#include <pxr/base/gf/camera.h>
#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/gf/range1f.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/tf/token.h>
#include <pxr/base/vt/array.h>
#include <pxr/base/work/loops.h>
#include <pxr/usd/ar/asset.h>
#include <pxr/usd/ar/resolvedPath.h>
#include <pxr/usd/ar/resolver.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/path.h>
#include <pxr/usd/usd/collectionAPI.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/primFlags.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usd/timeCode.h>
#include <pxr/usd/usdGeom/basisCurves.h>
#include <pxr/usd/usdGeom/camera.h>
#include <pxr/usd/usdGeom/imageable.h>
#include <pxr/usd/usdGeom/mesh.h>
#include <pxr/usd/usdGeom/pointInstancer.h>
#include <pxr/usd/usdGeom/points.h>
#include <pxr/usd/usdGeom/primvar.h>
#include <pxr/usd/usdGeom/primvarsAPI.h>
#include <pxr/usd/usdGeom/subset.h>
#include <pxr/usd/usdGeom/tokens.h>
#include <pxr/usd/usdGeom/xformCache.h>
#include <pxr/usd/usdLux/blackbody.h>
#include <pxr/usd/usdLux/cylinderLight.h>
#include <pxr/usd/usdLux/diskLight.h>
#include <pxr/usd/usdLux/distantLight.h>
#include <pxr/usd/usdLux/domeLight.h>
#include <pxr/usd/usdLux/domeLight_1.h>
#include <pxr/usd/usdLux/lightAPI.h>
#include <pxr/usd/usdLux/rectLight.h>
#include <pxr/usd/usdLux/shapingAPI.h>
#include <pxr/usd/usdLux/sphereLight.h>
#include <pxr/usd/usdLux/tokens.h>
#include <pxr/usd/usdShade/material.h>
#include <pxr/usd/usdShade/materialBindingAPI.h>
#include <pxr/usd/usdSkel/binding.h>
#include <pxr/usd/usdSkel/cache.h>
#include <pxr/usd/usdSkel/root.h>
#include <pxr/usd/usdSkel/skeleton.h>
#include <pxr/usd/usdSkel/skeletonQuery.h>
#include <pxr/usd/usdSkel/skinningQuery.h>
#include <pxr/usd/usdSkel/topology.h>
#include <pxr/usd/usdVol/volume.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <limits>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace usd_vk {

namespace {

glm::mat4 gfMatrixToGlm(const pxr::GfMatrix4d& m) {
    // OpenUSD uses row-vector multiplication (p' = p * M_usd, translation in row 3).
    // GLM uses column-vector multiplication (p' = M_glm * p, translation in col 3).
    // Copying m[c][r] -> out[c][r] transposes mathematically and maps exact USD transforms into GLM.
    glm::mat4 out(1.0f);
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            out[col][row] = static_cast<float>(m[col][row]);
        }
    }
    return out;
}

bool matricesDiffer(const glm::mat4& a, const glm::mat4& b, float eps = 1e-6f) {
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            if (std::abs(a[col][row] - b[col][row]) > eps) {
                return true;
            }
        }
    }
    return false;
}

float computeMatrixMaxLinearScale(const glm::mat4& m) {
    const float sx = glm::length(glm::vec3(m[0]));
    const float sy = glm::length(glm::vec3(m[1]));
    const float sz = glm::length(glm::vec3(m[2]));
    const float maxS = std::max({sx, sy, sz});
    return (std::isfinite(maxS) && maxS > 1e-8f) ? maxS : 1.0f;
}

std::string toLowerAsciiScene(const std::string& str) {
    std::string out;
    out.reserve(str.size());
    for (char ch : str) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

bool containsUdimTokenScene(const std::string& str) {
    return str.size() >= 6 && toLowerAsciiScene(str).find("<udim>") != std::string::npos;
}

bool endsWithString(const std::string& str, const std::string& suffix) {
    return suffix.size() <= str.size() && str.compare(str.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string anchorLightPathToLayer(const pxr::SdfLayerHandle& layer, const std::string& raw) {
    if (!layer || raw.empty()) {
        return {};
    }
    const std::string absPath = layer->ComputeAbsolutePath(raw);
    if (!absPath.empty() && std::filesystem::path(absPath).is_absolute()) {
        std::error_code ec;
        const std::filesystem::path p = std::filesystem::weakly_canonical(absPath, ec);
        return ec ? std::filesystem::path(absPath).lexically_normal().string() : p.string();
    }
    const std::string layerRealPath = layer->GetRealPath();
    if (!layerRealPath.empty()) {
        const std::filesystem::path joined = std::filesystem::path(layerRealPath).parent_path() / raw;
        std::error_code ec;
        const std::filesystem::path p = std::filesystem::weakly_canonical(joined, ec);
        return ec ? joined.lexically_normal().string() : p.string();
    }
    return {};
}

std::string resolveTextureAttributePath(const pxr::UsdAttribute& attr, pxr::UsdTimeCode timeCode) {
    if (!attr.IsValid()) {
        return {};
    }
    pxr::SdfAssetPath assetPath;
    if (!attr.Get(&assetPath, timeCode)) {
        return {};
    }
    const std::string& raw = assetPath.GetAssetPath();
    const std::string& resolved = assetPath.GetResolvedPath();
    if (!resolved.empty() && (!containsUdimTokenScene(raw) || containsUdimTokenScene(resolved))) {
        return resolved;
    }
    if (raw.empty()) {
        return {};
    }
    if (std::filesystem::path(raw).is_absolute()) {
        return raw;
    }

    for (const auto& spec : attr.GetPropertyStack(timeCode)) {
        if (spec && spec->GetLayer() && !spec->GetLayer()->IsAnonymous()) {
            const std::string anchored = anchorLightPathToLayer(spec->GetLayer(), raw);
            if (!anchored.empty()) {
                return anchored;
            }
        }
    }

    if (pxr::UsdPrim prim = attr.GetPrim()) {
        if (pxr::UsdStagePtr stage = prim.GetStage()) {
            if (pxr::SdfLayerHandle rootLayer = stage->GetRootLayer()) {
                const std::string anchored = anchorLightPathToLayer(rootLayer, raw);
                if (!anchored.empty()) {
                    return anchored;
                }
            }
        }
    }
    return raw;
}

template <typename T>
bool readLightAttr(const pxr::UsdPrim& prim, const pxr::UsdAttribute& modernAttr, const char* legacyAttrName,
                   pxr::UsdTimeCode timeCode, T& outValue) {
    if (modernAttr.IsValid() && modernAttr.HasAuthoredValue()) {
        if (modernAttr.Get(&outValue, timeCode)) {
            return true;
        }
    }
    if (legacyAttrName != nullptr) {
        const pxr::UsdAttribute legacyAttr = prim.GetAttribute(pxr::TfToken(legacyAttrName));
        if (legacyAttr.IsValid() && legacyAttr.HasAuthoredValue()) {
            if (legacyAttr.Get(&outValue, timeCode)) {
                return true;
            }
        }
    }
    if (modernAttr.IsValid()) {
        return modernAttr.Get(&outValue, timeCode);
    }
    return false;
}

std::string resolveLightTextureAttr(const pxr::UsdPrim& prim, const pxr::UsdAttribute& modernAttr,
                                    const char* legacyAttrName, pxr::UsdTimeCode timeCode) {
    if (modernAttr.IsValid() && modernAttr.HasAuthoredValue()) {
        const std::string p = resolveTextureAttributePath(modernAttr, timeCode);
        if (!p.empty()) {
            return p;
        }
    }
    if (legacyAttrName != nullptr) {
        const pxr::UsdAttribute legacyAttr = prim.GetAttribute(pxr::TfToken(legacyAttrName));
        if (legacyAttr.IsValid() && legacyAttr.HasAuthoredValue()) {
            const std::string p = resolveTextureAttributePath(legacyAttr, timeCode);
            if (!p.empty()) {
                return p;
            }
        }
    }
    if (modernAttr.IsValid()) {
        return resolveTextureAttributePath(modernAttr, timeCode);
    }
    return {};
}

glm::mat4 safeInverseMat4(const glm::mat4& m) {
    const float det = glm::determinant(m);
    if (!std::isfinite(det) || std::abs(det) <= 1e-12f) {
        return glm::mat4(1.0f);
    }
    return glm::inverse(m);
}

void applyLightWorldTransform(SceneLight& light, const glm::mat4& worldXf, float rawWidth, float rawHeight,
                              float rawRadius, double metersPerUnit, bool stageUpIsZ) {
    light.transform = worldXf;
    light.position = glm::vec3(worldXf[3]);

    const glm::vec3 axisX(worldXf[0]);
    const glm::vec3 axisY(worldXf[1]);
    const glm::vec3 axisZ(worldXf[2]);

    const float scaleX = glm::length(axisX);
    const float scaleY = glm::length(axisY);
    const float scaleZ = glm::length(axisZ);

    const float safeRawW = (std::isfinite(rawWidth) && rawWidth > 0.0f) ? rawWidth : 0.0f;
    const float safeRawH = (std::isfinite(rawHeight) && rawHeight > 0.0f) ? rawHeight : 0.0f;
    const float safeRawR = (std::isfinite(rawRadius) && rawRadius > 0.0f) ? rawRadius : 0.0f;

    glm::vec3 u = (scaleX > 1e-6f) ? (axisX / scaleX) : glm::vec3(1.0f, 0.0f, 0.0f);
    glm::vec3 v = (scaleY > 1e-6f) ? (axisY / scaleY) : glm::vec3(0.0f, 1.0f, 0.0f);
    glm::vec3 z = (scaleZ > 1e-6f) ? (axisZ / scaleZ) : glm::vec3(0.0f, 0.0f, 1.0f);

    // Orthonormalize frame for stable tangentU / tangentV / direction & DomeLight rotation
    glm::vec3 orthoV = v - z * glm::dot(z, v);
    if (glm::length(orthoV) > 1e-5f) {
        v = glm::normalize(orthoV);
    } else {
        const glm::vec3 ref = (std::abs(z.y) < 0.99f) ? glm::vec3(0.0f, 1.0f, 0.0f) : glm::vec3(1.0f, 0.0f, 0.0f);
        v = glm::normalize(glm::cross(z, ref));
    }
    glm::vec3 orthoU = glm::cross(v, z);
    if (glm::length(orthoU) > 1e-5f) {
        u = glm::normalize(orthoU);
        if (glm::dot(u, axisX) < 0.0f) {
            u = -u;
        }
    }

    light.tangentU = u;
    light.tangentV = v;
    // UsdLux convention: lights emit along local -Z
    light.direction = -z;

    light.width = safeRawW * ((scaleX > 1e-6f) ? scaleX : 1.0f);
    if (light.isCylinder) {
        // CylinderLight axis is local X; radial cross-section lies in local YZ plane
        const float yzScale = 0.5f * (scaleY + scaleZ);
        light.radius = safeRawR * ((yzScale > 1e-6f) ? yzScale : 1.0f);
        light.height = 2.0f * light.radius;
    } else if (light.type == LightType::Disk) {
        // DiskLight lies in local XY plane (ignore local Z scale!)
        const float xyScale = 0.5f * (scaleX + scaleY);
        light.radius = safeRawR * ((xyScale > 1e-6f) ? xyScale : 1.0f);
        light.height = safeRawH * ((scaleY > 1e-6f) ? scaleY : 1.0f);
    } else {
        light.height = safeRawH * ((scaleY > 1e-6f) ? scaleY : 1.0f);
        const float avgScale = (scaleX + scaleY + scaleZ) / 3.0f;
        light.radius = safeRawR * ((avgScale > 1e-6f) ? avgScale : 1.0f);
    }

    // Physical metersPerUnit^2 scale factor for normalize=true area lights so cm (mpu=0.01) scenes
    // preserve physical irradiance rather than blowing up 10,000x.
    const bool isAreaLight = (light.type == LightType::Rect || light.type == LightType::Sphere ||
                              light.type == LightType::Disk || light.isCylinder);
    const float mpuF = (std::isfinite(metersPerUnit) && metersPerUnit > 0.0) ? static_cast<float>(metersPerUnit) : 1.0f;
    light.normalizeAreaScale = isAreaLight ? (mpuF * mpuF) : 1.0f;

    // DomeLight world-to-local rotation matrix mapping world rays to Y-up equirectangular coordinates
    if (light.type == LightType::Dome) {
        glm::mat3 localToWorld(u, v, z);
        if (glm::determinant(localToWorld) < 0.0f) {
            localToWorld[0] = -localToWorld[0];
        }
        glm::mat3 worldToLocal = glm::transpose(localToWorld);
        const bool poleIsLocalZ = (light.domePoleAxis == "Z") || (light.domePoleAxis == "scene" && stageUpIsZ);
        if (poleIsLocalZ) {
            // Map dome local +Z pole to Y-up equirectangular +Y pole
            const glm::mat3 zPoleToYPole =
                glm::mat3(glm::rotate(glm::mat4(1.0f), glm::radians(-90.0f), glm::vec3(1.0f, 0.0f, 0.0f)));
            worldToLocal = zPoleToYPole * worldToLocal;
        }
        light.domeWorldToLocal = worldToLocal;
    } else {
        light.domeWorldToLocal = glm::mat3(1.0f);
    }
}

void populateLightAttributes(const pxr::UsdPrim& prim, pxr::UsdTimeCode tc, SceneLight& light, float& outRawWidth,
                             float& outRawHeight, float& outRawRadius) {
    const pxr::UsdLuxLightAPI lightAPI(prim);

    light.color = glm::vec3(1.0f, 1.0f, 1.0f);
    pxr::GfVec3f color(1.0f, 1.0f, 1.0f);
    if (readLightAttr(prim, lightAPI.GetColorAttr(), "color", tc, color)) {
        light.color = glm::vec3(std::isfinite(color[0]) ? color[0] : 1.0f, std::isfinite(color[1]) ? color[1] : 1.0f,
                                std::isfinite(color[2]) ? color[2] : 1.0f);
    }

    bool enableColorTemp = false;
    if (readLightAttr(prim, lightAPI.GetEnableColorTemperatureAttr(), "enableColorTemperature", tc, enableColorTemp) &&
        enableColorTemp) {
        float colorTemp = 6500.0f;
        readLightAttr(prim, lightAPI.GetColorTemperatureAttr(), "colorTemperature", tc, colorTemp);
        if (std::isfinite(colorTemp) && colorTemp > 0.0f) {
            const pxr::GfVec3f bb = pxr::UsdLuxBlackbodyTemperatureAsRgb(colorTemp);
            light.color *= glm::vec3(bb[0], bb[1], bb[2]);
        }
    }

    float intensity = 1.0f;
    if (readLightAttr(prim, lightAPI.GetIntensityAttr(), "intensity", tc, intensity) && std::isfinite(intensity)) {
        light.intensity = intensity;
    } else {
        light.intensity = 1.0f;
    }

    float exposure = 0.0f;
    if (readLightAttr(prim, lightAPI.GetExposureAttr(), "exposure", tc, exposure) && std::isfinite(exposure)) {
        light.exposure = exposure;
    } else {
        light.exposure = 0.0f;
    }

    bool normalize = false;
    if (readLightAttr(prim, lightAPI.GetNormalizeAttr(), "normalize", tc, normalize)) {
        light.normalize = normalize;
    } else {
        light.normalize = false;
    }

    float diffuseScale = 1.0f;
    if (readLightAttr(prim, lightAPI.GetDiffuseAttr(), "diffuse", tc, diffuseScale) && std::isfinite(diffuseScale)) {
        light.diffuseScale = std::max(diffuseScale, 0.0f);
    } else {
        light.diffuseScale = 1.0f;
    }

    float specularScale = 1.0f;
    if (readLightAttr(prim, lightAPI.GetSpecularAttr(), "specular", tc, specularScale) &&
        std::isfinite(specularScale)) {
        light.specularScale = std::max(specularScale, 0.0f);
    } else {
        light.specularScale = 1.0f;
    }

    bool visPrimary = true;
    if (const pxr::UsdAttribute visAttr = prim.GetAttribute(pxr::TfToken("inputs:visibleInPrimaryRay"));
        visAttr.IsValid() && visAttr.HasAuthoredValue()) {
        visAttr.Get(&visPrimary, tc);
    } else if (const pxr::UsdAttribute legacyVis = prim.GetAttribute(pxr::TfToken("visibleInPrimaryRay"));
               legacyVis.IsValid() && legacyVis.HasAuthoredValue()) {
        legacyVis.Get(&visPrimary, tc);
    }
    light.visibleInPrimaryRay = visPrimary;

    // UsdLuxShapingAPI (spotlights / directional focus / IES)
    light.shapingConeAngle = 180.0f;
    light.shapingConeSoftness = 0.0f;
    light.shapingFocus = 0.0f;
    light.shapingIesFile.clear();
    {
        const pxr::UsdLuxShapingAPI shaping(prim);
        float coneAngle = 180.0f;
        if (readLightAttr(prim, shaping.GetShapingConeAngleAttr(), "shaping:cone:angle", tc, coneAngle) &&
            std::isfinite(coneAngle)) {
            light.shapingConeAngle = std::clamp(coneAngle, 0.0f, 180.0f);
        }
        float coneSoft = 0.0f;
        if (readLightAttr(prim, shaping.GetShapingConeSoftnessAttr(), "shaping:cone:softness", tc, coneSoft) &&
            std::isfinite(coneSoft)) {
            light.shapingConeSoftness = std::clamp(coneSoft, 0.0f, 1.0f);
        }
        float focus = 0.0f;
        if (readLightAttr(prim, shaping.GetShapingFocusAttr(), "shaping:focus", tc, focus) && std::isfinite(focus)) {
            light.shapingFocus = std::max(focus, 0.0f);
        }
        light.shapingIesFile = resolveLightTextureAttr(prim, shaping.GetShapingIesFileAttr(), "shaping:ies:file", tc);
    }

    outRawWidth = 1.0f;
    outRawHeight = 1.0f;
    outRawRadius = 0.5f;
    light.twoSided = false;
    light.isCylinder = false;
    light.treatAsPoint = false;
    light.treatAsLine = false;
    light.domePoleAxis.clear();
    light.domeTextureFormat.clear();
    light.texturePath.clear();

    if (prim.IsA<pxr::UsdLuxDistantLight>()) {
        light.type = LightType::Distant;
        const pxr::UsdLuxDistantLight dl(prim);
        float angle = 0.53f;
        if (readLightAttr(prim, dl.GetAngleAttr(), "angle", tc, angle) && std::isfinite(angle)) {
            light.angle = std::max(angle, 0.0f);
        }
    } else if (prim.IsA<pxr::UsdLuxRectLight>()) {
        light.type = LightType::Rect;
        const pxr::UsdLuxRectLight rl(prim);
        readLightAttr(prim, rl.GetWidthAttr(), "width", tc, outRawWidth);
        readLightAttr(prim, rl.GetHeightAttr(), "height", tc, outRawHeight);
        light.texturePath = resolveLightTextureAttr(prim, rl.GetTextureFileAttr(), "texture:file", tc);
    } else if (prim.IsA<pxr::UsdLuxSphereLight>()) {
        light.type = LightType::Sphere;
        const pxr::UsdLuxSphereLight sl(prim);
        readLightAttr(prim, sl.GetRadiusAttr(), "radius", tc, outRawRadius);
        bool treatAsPt = false;
        if (readLightAttr(prim, sl.GetTreatAsPointAttr(), "treatAsPoint", tc, treatAsPt)) {
            light.treatAsPoint = treatAsPt;
        }
    } else if (prim.IsA<pxr::UsdLuxDiskLight>()) {
        light.type = LightType::Disk;
        const pxr::UsdLuxDiskLight dkl(prim);
        readLightAttr(prim, dkl.GetRadiusAttr(), "radius", tc, outRawRadius);
    } else if (prim.IsA<pxr::UsdLuxCylinderLight>()) {
        light.type = LightType::Rect;
        light.twoSided = true;
        light.isCylinder = true;
        const pxr::UsdLuxCylinderLight cl(prim);
        float cylLength = 1.0f;
        float cylRadius = 0.5f;
        readLightAttr(prim, cl.GetLengthAttr(), "length", tc, cylLength);
        readLightAttr(prim, cl.GetRadiusAttr(), "radius", tc, cylRadius);
        bool treatAsLn = false;
        if (readLightAttr(prim, cl.GetTreatAsLineAttr(), "treatAsLine", tc, treatAsLn)) {
            light.treatAsLine = treatAsLn;
        }
        outRawWidth = std::max(std::isfinite(cylLength) ? cylLength : 1.0f, 1e-4f);
        outRawRadius = std::max(std::isfinite(cylRadius) ? cylRadius : 0.5f, 1e-4f);
        outRawHeight = 2.0f * outRawRadius;
    } else if (prim.IsA<pxr::UsdLuxDomeLight>()) {
        light.type = LightType::Dome;
        const pxr::UsdLuxDomeLight dome(prim);
        light.texturePath = resolveLightTextureAttr(prim, dome.GetTextureFileAttr(), "texture:file", tc);
        pxr::TfToken texFmt;
        if (readLightAttr(prim, dome.GetTextureFormatAttr(), "texture:format", tc, texFmt) && !texFmt.IsEmpty()) {
            light.domeTextureFormat = texFmt.GetString();
        }
    } else if (prim.IsA<pxr::UsdLuxDomeLight_1>()) {
        light.type = LightType::Dome;
        const pxr::UsdLuxDomeLight_1 dome1(prim);
        light.texturePath = resolveLightTextureAttr(prim, dome1.GetTextureFileAttr(), "texture:file", tc);
        pxr::TfToken texFmt;
        if (readLightAttr(prim, dome1.GetTextureFormatAttr(), "texture:format", tc, texFmt) && !texFmt.IsEmpty()) {
            light.domeTextureFormat = texFmt.GetString();
        }
        pxr::TfToken poleAxis;
        if (dome1.GetPoleAxisAttr().Get(&poleAxis, tc) && !poleAxis.IsEmpty()) {
            light.domePoleAxis = poleAxis.GetString();
        } else {
            light.domePoleAxis = "scene";
        }
    }

    outRawWidth = std::max(std::isfinite(outRawWidth) ? outRawWidth : 0.0f, 0.0f);
    outRawHeight = std::max(std::isfinite(outRawHeight) ? outRawHeight : 0.0f, 0.0f);
    outRawRadius = std::max(std::isfinite(outRawRadius) ? outRawRadius : 0.0f, 0.0f);
}

void applyCameraWorldTransform(SceneCamera& cam, const glm::mat4& worldXf) {
    cam.transform = worldXf;
    cam.position = glm::vec3(worldXf[3]);

    const glm::vec3 axisX(worldXf[0]);
    const glm::vec3 axisY(worldXf[1]);
    const glm::vec3 axisZ(worldXf[2]);

    const float lenY = glm::length(axisY);
    const float lenZ = glm::length(axisZ);

    // USD cameras look down local -Z; orthonormalize sheared/mirrored bases cleanly
    const glm::vec3 fwd = (std::isfinite(lenZ) && lenZ > 1e-6f) ? (-axisZ / lenZ) : glm::vec3(0.0f, 0.0f, -1.0f);
    glm::vec3 rawUp = (std::isfinite(lenY) && lenY > 1e-6f) ? (axisY / lenY) : glm::vec3(0.0f, 1.0f, 0.0f);
    glm::vec3 orthoUp = rawUp - fwd * glm::dot(fwd, rawUp);
    if (glm::length(orthoUp) > 1e-5f) {
        orthoUp = glm::normalize(orthoUp);
    } else {
        const glm::vec3 fallback =
            (std::abs(fwd.y) < 0.99f) ? glm::vec3(0.0f, 1.0f, 0.0f) : glm::vec3(0.0f, 0.0f, -1.0f);
        orthoUp = glm::normalize(fallback - fwd * glm::dot(fwd, fallback));
    }
    glm::vec3 right = glm::cross(fwd, orthoUp);
    const float rLen = glm::length(right);
    right = (rLen > 1e-5f) ? (right / rLen) : glm::vec3(1.0f, 0.0f, 0.0f);
    // Recompute up to guarantee exact orthonormal right-handed basis (right, up, -forward)
    orthoUp = glm::normalize(glm::cross(right, fwd));

    cam.forward = fwd;
    cam.right = right;
    cam.up = orthoUp;
}

void populateCameraOptics(const pxr::UsdGeomCamera& usdCam, pxr::UsdTimeCode tc, const glm::mat4& worldXf,
                          double metersPerUnit, SceneCamera& cam) {
    const pxr::GfCamera gfCam = usdCam.GetCamera(tc);

    const float rawFocal = gfCam.GetFocalLength();
    const float rawHAp = gfCam.GetHorizontalAperture();
    const float rawVAp = gfCam.GetVerticalAperture();
    const float rawHOff = gfCam.GetHorizontalApertureOffset();
    const float rawVOff = gfCam.GetVerticalApertureOffset();

    cam.focalLength = (std::isfinite(rawFocal) && rawFocal > 1e-4f) ? rawFocal : 50.0f;
    cam.horizontalAperture = (std::isfinite(rawHAp) && rawHAp > 1e-4f) ? rawHAp : 20.955f;
    cam.verticalAperture = (std::isfinite(rawVAp) && rawVAp > 1e-4f) ? rawVAp : 15.2908f;
    cam.horizontalApertureOffset = std::isfinite(rawHOff) ? rawHOff : 0.0f;
    cam.verticalApertureOffset = std::isfinite(rawVOff) ? rawVOff : 0.0f;

    float fovY = gfCam.GetFieldOfView(pxr::GfCamera::FOVVertical);
    float fovX = gfCam.GetFieldOfView(pxr::GfCamera::FOVHorizontal);
    if (!std::isfinite(fovY) || fovY <= 1e-3f || fovY >= 179.9f) {
        fovY = glm::degrees(2.0f * std::atan(cam.verticalAperture / (2.0f * cam.focalLength)));
    }
    if (!std::isfinite(fovX) || fovX <= 1e-3f || fovX >= 179.9f) {
        fovX = glm::degrees(2.0f * std::atan(cam.horizontalAperture / (2.0f * cam.focalLength)));
    }
    cam.fovYDegrees = std::clamp(fovY, 1.0f, 175.0f);
    cam.fovXDegrees = std::clamp(fovX, 1.0f, 175.0f);

    const float lenZ = glm::length(glm::vec3(worldXf[2]));
    const float mpuF = (std::isfinite(metersPerUnit) && metersPerUnit > 0.0) ? static_cast<float>(metersPerUnit) : 1.0f;
    const float clipScale = (std::isfinite(lenZ) && lenZ > 1e-6f) ? lenZ : mpuF;

    const pxr::GfRange1f clipRange = gfCam.GetClippingRange();
    float nearVal = clipRange.GetMin() * clipScale;
    float farVal = clipRange.GetMax() * clipScale;
    if (!std::isfinite(nearVal) || nearVal <= 1e-5f) {
        nearVal = 0.01f;
    }
    if (!std::isfinite(farVal) || farVal <= nearVal + 1e-3f) {
        farVal = std::max(nearVal + 1.0f, 1000.0f);
    }
    cam.nearClip = nearVal;
    cam.farClip = farVal;

    cam.isOrthographic = (gfCam.GetProjection() == pxr::GfCamera::Orthographic);
    if (cam.isOrthographic) {
        // USD GfCamera orthographic aperture is in tenths of scene units
        cam.orthoWidth = cam.horizontalAperture * 0.1f * clipScale;
        cam.orthoHeight = cam.verticalAperture * 0.1f * clipScale;
    } else {
        cam.orthoWidth = 0.0f;
        cam.orthoHeight = 0.0f;
    }

    // 2028 optics socket: focusDistance, fStop, shutter:open/close (backward-compatible 0 defaults)
    const float rawFocus = gfCam.GetFocusDistance();
    cam.focusDistance = (std::isfinite(rawFocus) && rawFocus > 0.0f) ? (rawFocus * clipScale) : 0.0f;
    const float rawFStop = gfCam.GetFStop();
    cam.fStop = (std::isfinite(rawFStop) && rawFStop > 0.0f) ? rawFStop : 0.0f;
    double rawShutterOpen = 0.0;
    double rawShutterClose = 0.0;
    if (usdCam.GetShutterOpenAttr().Get(&rawShutterOpen, tc) && std::isfinite(rawShutterOpen)) {
        cam.shutterOpen = rawShutterOpen;
    } else {
        cam.shutterOpen = 0.0;
    }
    if (usdCam.GetShutterCloseAttr().Get(&rawShutterClose, tc) && std::isfinite(rawShutterClose)) {
        cam.shutterClose = rawShutterClose;
    } else {
        cam.shutterClose = 0.0;
    }
}

bool isUsdLuxLightPrim(const pxr::UsdPrim& prim) {
    return prim.IsA<pxr::UsdLuxDistantLight>() || prim.IsA<pxr::UsdLuxRectLight>() ||
           prim.IsA<pxr::UsdLuxSphereLight>() || prim.IsA<pxr::UsdLuxDiskLight>() ||
           prim.IsA<pxr::UsdLuxCylinderLight>() || prim.IsA<pxr::UsdLuxDomeLight>() ||
           prim.IsA<pxr::UsdLuxDomeLight_1>();
}

bool isPurposeAllowed(const pxr::TfToken& purpose, RenderPurposeMode mode) {
    if (purpose == pxr::UsdGeomTokens->guide) {
        return false;
    }
    switch (mode) {
    case RenderPurposeMode::Render: return purpose != pxr::UsdGeomTokens->proxy;
    case RenderPurposeMode::Proxy: return purpose != pxr::UsdGeomTokens->render;
    case RenderPurposeMode::RenderAndProxy: return true;
    }
    return purpose != pxr::UsdGeomTokens->proxy;
}

bool isPrimVisibleAndRenderable(const pxr::UsdPrim& prim, pxr::UsdTimeCode timeCode, RenderPurposeMode purposeMode) {
    if (!prim.IsValid()) {
        return false;
    }
    if (prim.IsA<pxr::UsdGeomImageable>()) {
        const pxr::UsdGeomImageable img(prim);
        if (img.ComputeVisibility(timeCode) == pxr::UsdGeomTokens->invisible) {
            return false;
        }
        const pxr::TfToken purpose = img.ComputePurpose();
        if (!isPurposeAllowed(purpose, purposeMode)) {
            return false;
        }
    }
    return true;
}

bool isProtoSubtreePrimRenderable(const pxr::UsdPrim& pmPrim, const pxr::UsdPrim& protoRoot, pxr::UsdTimeCode timeCode,
                                  RenderPurposeMode purposeMode) {
    if (!pmPrim.IsValid()) {
        return false;
    }
    if (pmPrim.IsA<pxr::UsdGeomImageable>()) {
        const pxr::UsdGeomImageable img(pmPrim);
        // Check local visibility inside the prototype subtree without rejecting
        // prototypes housed under an intentionally hidden Prototypes container.
        pxr::UsdPrim cur = pmPrim;
        while (cur.IsValid()) {
            if (cur.IsA<pxr::UsdGeomImageable>()) {
                pxr::TfToken vis = pxr::UsdGeomTokens->inherited;
                if (pxr::UsdGeomImageable(cur).GetVisibilityAttr().Get(&vis, timeCode) &&
                    vis == pxr::UsdGeomTokens->invisible) {
                    return false;
                }
            }
            if (cur == protoRoot) {
                break;
            }
            cur = cur.GetParent();
        }
        const pxr::TfToken purpose = img.ComputePurpose();
        if (!isPurposeAllowed(purpose, purposeMode)) {
            return false;
        }
    }
    return true;
}

void cacheEmbeddedAssetIfNeeded(const std::string& resolvedPath,
                                std::unordered_map<std::string, std::vector<uint8_t>>& cache) {
    if (resolvedPath.empty() || containsUdimTokenScene(resolvedPath) || cache.find(resolvedPath) != cache.end()) {
        return;
    }

    // Only read through OpenUSD ArResolver for packaged assets (e.g. `.usdz[inner/tex.jpg]`)
    // or non-regular filesystem paths that std::filesystem / stb_image cannot open directly.
    const bool isPackagePath = (resolvedPath.find('[') != std::string::npos);
    if (!isPackagePath) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(resolvedPath, ec) && !ec) {
            return;
        }
    }

    auto& resolver = pxr::ArGetResolver();
    pxr::ArResolvedPath arPath(resolvedPath);
    std::shared_ptr<pxr::ArAsset> asset = resolver.OpenAsset(arPath);
    if (!asset) {
        arPath = resolver.Resolve(resolvedPath);
        if (!arPath.empty()) {
            asset = resolver.OpenAsset(arPath);
        }
    }
    if (!asset) {
        return;
    }

    const size_t assetSize = asset->GetSize();
    if (assetSize == 0) {
        return;
    }

    std::vector<uint8_t> bytes(assetSize);
    const size_t bytesRead = asset->Read(bytes.data(), assetSize, 0);
    if (bytesRead == assetSize) {
        cache.emplace(resolvedPath, std::move(bytes));
    }
}

void cacheMaterialEmbeddedAssets(const UsdMaterialData& mat,
                                 std::unordered_map<std::string, std::vector<uint8_t>>& cache) {
    cacheEmbeddedAssetIfNeeded(mat.baseColorTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.metallicTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.roughnessTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.normalTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.emissionTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.coatRoughnessTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.transmissionTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.transmissionColorTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.specularColorTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.iorTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.opacityTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.occlusionTexture, cache);
}

bool extractRestVertexNormals(const pxr::UsdGeomMesh& usdMesh, size_t expectedPointCount,
                              pxr::UsdTimeCode fallbackTimeCode, pxr::VtVec3fArray& outNormals) {
    outNormals.clear();
    if (expectedPointCount == 0) {
        return false;
    }

    auto tryReadNormalsAt = [&](pxr::UsdTimeCode readTc) -> bool {
        // 1. Check primvars:normals first (standard for glTF/USDZ assets such as BrainStem, CesiumMan, RiggedFigure)
        const pxr::UsdGeomPrimvarsAPI primvarsAPI(usdMesh);
        const pxr::UsdGeomPrimvar normalsPv = primvarsAPI.GetPrimvar(pxr::TfToken("normals"));
        if (normalsPv && normalsPv.HasValue()) {
            const pxr::TfToken interp = normalsPv.GetInterpolation();
            if (interp == pxr::UsdGeomTokens->vertex || interp == pxr::UsdGeomTokens->varying) {
                pxr::VtVec3fArray flattened;
                if (normalsPv.ComputeFlattened(&flattened, readTc) && flattened.size() == expectedPointCount) {
                    outNormals = std::move(flattened);
                    return true;
                }
            }
        }

        // 2. Fallback to legacy UsdGeomPointBased `normals` attribute
        const pxr::TfToken attrInterp = usdMesh.GetNormalsInterpolation();
        if (attrInterp == pxr::UsdGeomTokens->vertex || attrInterp == pxr::UsdGeomTokens->varying) {
            pxr::VtVec3fArray attrNormals;
            if (usdMesh.GetNormalsAttr().Get(&attrNormals, readTc) && attrNormals.size() == expectedPointCount) {
                outNormals = std::move(attrNormals);
                return true;
            }
        }
        return false;
    };

    if (tryReadNormalsAt(pxr::UsdTimeCode::Default())) {
        return true;
    }
    if (!fallbackTimeCode.IsDefault()) {
        return tryReadNormalsAt(fallbackTimeCode);
    }
    return false;
}

MeshData buildMeshDataFromPrototype(const Mesh& proto, const glm::mat4& worldTransform, const std::string& primPath,
                                    const std::string& name, int32_t materialIndex, const std::string& materialPath,
                                    const std::vector<SubMesh>& subMeshes,
                                    const std::vector<UsdMaterialData>& materials, bool isInstance,
                                    bool isPointInstance, int32_t instanceIndex, bool isSkinned) {
    MeshData md;
    // Share prototype geometry without deep-copying CPU vertex/index arrays for USD
    // scenegraph instances and PointInstancers (eliminates N× CPU RAM duplication).
    // Non-instanced meshes retain direct arrays for backward compatibility and CPU skinning.
    if (!isInstance && !isPointInstance) {
        md.vertices = proto.getVertices();
        md.indices = proto.getIndices();
        md.normals = proto.getNormals();
        md.tangents = proto.getTangents();
        md.texCoords = proto.getUVs();
        md.colors = proto.getColors();
    }
    md.subMeshes = subMeshes;

    md.transform = worldTransform;
    decomposeTransformMatrix(md.transform, md.translation, md.rotation, md.scale);

    md.name = name;
    md.primPath = primPath;
    md.prototypePath = proto.getPrimPath();
    md.prototypeId = proto.getPrototypeId();
    md.materialIndex = materialIndex;
    md.materialPath = materialPath;
    md.instanceIndex = instanceIndex;
    md.isInstance = isInstance;
    md.isPointInstance = isPointInstance;
    md.isSkinned = isSkinned;
    md.isDynamicGeometry = proto.isDynamicGeometry();
    md.isBasisCurves = proto.isBasisCurves();

    md.localBounds = proto.getLocalBounds();
    md.worldBounds = transformBounds(md.localBounds, md.transform);

    // Populate convenience preview PBR fields & emissive flag from bound material(s)
    bool emissive = false;
    if (materialIndex >= 0 && static_cast<size_t>(materialIndex) < materials.size()) {
        const UsdMaterialData& mat = materials[static_cast<size_t>(materialIndex)];
        md.baseColor = mat.baseColor;
        md.metallic = mat.baseMetalness;
        md.roughness = mat.specularRoughness;
        emissive = mat.isEmissive();
    }
    for (const auto& sm : md.subMeshes) {
        if (sm.materialIndex >= 0 && static_cast<size_t>(sm.materialIndex) < materials.size()) {
            if (materials[static_cast<size_t>(sm.materialIndex)].isEmissive()) {
                emissive = true;
            }
        }
    }
    md.isEmissive = emissive;

    return md;
}

std::vector<glm::mat4> computeMeshSkinningMatrices(const pxr::VtMatrix4dArray& skelSkinXforms,
                                                   const pxr::UsdSkelSkinningQuery& skinningQuery,
                                                   const glm::mat4& geomBindTransform) {
    if (skelSkinXforms.empty()) {
        return {};
    }

    pxr::VtMatrix4dArray effectiveXforms = skelSkinXforms;
    const pxr::UsdSkelAnimMapperRefPtr& mapper = skinningQuery.GetJointMapper();
    if (mapper && !mapper->IsIdentity() && !mapper->IsNull()) {
        pxr::VtMatrix4dArray remapped;
        if (mapper->RemapTransforms(skelSkinXforms, &remapped) && !remapped.empty()) {
            effectiveXforms = std::move(remapped);
        }
    }

    std::vector<glm::mat4> result;
    result.reserve(effectiveXforms.size());
    for (const pxr::GfMatrix4d& sm : effectiveXforms) {
        result.push_back(gfMatrixToGlm(sm) * geomBindTransform);
    }
    return result;
}

} // namespace

struct Scene::Impl {
    struct AnimatedMeshBinding {
        uint32_t meshIndex = 0;
        pxr::SdfPath primPath;
    };

    struct PointInstancerProtoMesh {
        int32_t prototypeId = -1;
        pxr::SdfPath protoRootPath;
        pxr::SdfPath protoMeshPath;
        glm::mat4 relToProtoRoot{1.0f};
        bool resetsStack = false;
        int32_t materialIndex = -1;
        std::string materialPath;
        std::vector<SubMesh> subMeshes;
    };

    struct PointInstancerInstanceSlot {
        uint32_t meshIndex = 0;
        size_t rawInstanceIndex = 0;
        size_t protoGroupIndex = 0;
        size_t protoSubMeshEntryIndex = 0;
    };

    struct PointInstancerBinding {
        pxr::SdfPath instancerPath;
        std::vector<std::vector<PointInstancerProtoMesh>> protoGroups;
        std::vector<PointInstancerInstanceSlot> slots;
        bool maskOrProtoTimeVarying = false;
        size_t initialRawInstanceCount = 0;
    };

    struct LightBinding {
        uint32_t lightIndex = 0;
        pxr::SdfPath primPath;
        float rawWidth = 1.0f;
        float rawHeight = 1.0f;
        float rawRadius = 0.5f;
    };

    struct CameraBinding {
        uint32_t cameraIndex = 0;
        pxr::SdfPath primPath;
    };

    struct VolumeBinding {
        uint32_t volumeIndex = 0;
        pxr::SdfPath primPath;
        bool isTimeVarying = false;
    };

    struct SkinnedMeshBinding {
        uint32_t meshIndex = 0;
        uint32_t skeletonIndex = 0;
        uint32_t gpuSkinnedIndex = 0;
        int32_t prototypeId = -1;
        pxr::SdfPath meshPath;
        pxr::UsdSkelSkinningQuery skinningQuery;
        pxr::VtVec3fArray restPoints;
        pxr::VtVec3fArray restNormals;
        bool hasRestNormals = false;
    };

    struct TimeSampledMeshPrototype {
        int32_t prototypeId = -1;
        pxr::SdfPath geomPrimPath;
        pxr::SdfPath bindingPrimPath;
        std::string preferredUvPrimvar;
        bool topologyTimeVarying = false;
        bool normalsTimeVarying = false;
        bool normalsVertexAligned = false;
        bool normalsFromPrimvar = false;
        std::vector<uint32_t> meshIndices;
    };

    struct TimeSampledCurvePrototype {
        int32_t prototypeId = -1;
        pxr::SdfPath geomPrimPath;
        pxr::SdfPath bindingPrimPath;
        std::string preferredUvPrimvar;
        bool topologyTimeVarying = false;
        bool useRibbon = false;
        uint32_t radialSegments = 6;
        uint32_t subdivisionsPerSegment = 4;
        uint32_t strandStride = 1;
        uint64_t maxVertices = 0;
        float localToWorldScale = 1.0f;
        bool hasLockedStrandMask = false;
        std::vector<uint8_t> lockedStrandMask;
        std::vector<uint32_t> meshIndices;
    };

    struct TimeSampledPointsPrototype {
        int32_t prototypeId = -1;
        pxr::SdfPath geomPrimPath;
        pxr::SdfPath bindingPrimPath;
        std::vector<uint32_t> meshIndices;
    };

    struct SkeletonBinding {
        uint32_t skeletonIndex = 0;
        pxr::SdfPath skeletonPath;
        pxr::UsdSkelSkeletonQuery skelQuery;
    };

    glm::mat4 stageRootTransform{1.0f};
    double metersPerUnit = 1.0;
    bool stageUpIsZ = false;

    pxr::UsdSkelCache skelCache;
    std::vector<AnimatedMeshBinding> animatedMeshes;
    std::vector<PointInstancerBinding> pointInstancers;
    std::vector<LightBinding> lightBindings;
    std::vector<CameraBinding> cameraBindings;
    std::vector<VolumeBinding> volumeBindings;
    std::vector<SkeletonBinding> skeletonBindings;
    std::vector<SkinnedMeshBinding> skinnedMeshBindings;
    std::vector<TimeSampledMeshPrototype> timeSampledMeshes;
    std::vector<TimeSampledCurvePrototype> timeSampledCurves;
    std::vector<TimeSampledPointsPrototype> timeSampledPoints;
    std::unordered_map<int32_t, size_t> protoIdToTimeSampledMeshIdx;
    std::unordered_map<int32_t, size_t> protoIdToTimeSampledCurveIdx;
    std::unordered_map<int32_t, size_t> protoIdToTimeSampledPointsIdx;
    std::unordered_map<std::string, int32_t> hierarchyPathToIndex;
    std::vector<bool> hierarchyLocalVisible;
    std::vector<bool> hierarchyGlimpseHidden;
    std::unordered_map<std::string, bool> primVisibilityOverrides;

    void clearBindings() {
        skelCache.Clear();
        animatedMeshes.clear();
        pointInstancers.clear();
        lightBindings.clear();
        cameraBindings.clear();
        volumeBindings.clear();
        skeletonBindings.clear();
        skinnedMeshBindings.clear();
        timeSampledMeshes.clear();
        timeSampledCurves.clear();
        timeSampledPoints.clear();
        protoIdToTimeSampledMeshIdx.clear();
        protoIdToTimeSampledCurveIdx.clear();
        protoIdToTimeSampledPointsIdx.clear();
        hierarchyPathToIndex.clear();
        hierarchyLocalVisible.clear();
        hierarchyGlimpseHidden.clear();
        stageRootTransform = glm::mat4(1.0f);
        metersPerUnit = 1.0;
        stageUpIsZ = false;
    }
};

Scene::Scene() : m_impl(std::make_unique<Impl>()), m_stage(std::make_unique<USDStage>()) {}

Scene::~Scene() {
    clear();
}

void Scene::clear() {
    m_meshes.clear();
    m_prototypes.clear();
    m_instances.clear();
    m_materials.clear();
    m_lights.clear();
    m_cameras.clear();
    m_skeletons.clear();
    m_volumes.clear();
    m_hierarchy.clear();
    m_variantSets.clear();
    m_skeletonInspectors.clear();
    m_gpuSkinnedMeshes.clear();
    m_dynamicPrototypeIds.clear();
    m_dirtyDynamicPrototypeIds.clear();
    m_prototypeVertexRevisions.clear();
    m_embeddedAssets.clear();

    if (m_impl) {
        m_impl->clearBindings();
        m_impl->primVisibilityOverrides.clear();
    }
    if (m_stage) {
        m_stage->unload();
    }

    m_filePath.clear();
    m_loadOptions = SceneLoadOptions{};
    m_loaded = false;
    m_hasEvaluatedTimeCode = false;
    m_hasPendingTransformVelocity = false;
    m_dynamicVertexMotionSuppressed = false;
    m_shadowExcludeGroupCount = 0;
    m_totalCurveVertexCount = 0;
    m_totalCurveSegmentCount = 0;
    m_bounds = usd_vk::Bounds{};
    m_minBounds = glm::vec3(0.0f);
    m_maxBounds = glm::vec3(1.0f);
    m_startTimeCode = 0.0;
    m_endTimeCode = 0.0;
    m_fps = 24.0;
    m_currentTimeCode = 0.0;

    ++m_geometryRevision;
    ++m_dynamicVertexRevision;
    ++m_transformRevision;
    ++m_lightRevision;
    ++m_revision;
}

bool Scene::load(const std::string& filePath, bool loadPayloads) {
    SceneLoadOptions options;
    options.loadPayloads = loadPayloads;
    return load(filePath, options);
}

bool Scene::loadFromFile(const std::string& filePath, const SceneLoadOptions& options) {
    return load(filePath, options);
}

bool Scene::load(const std::string& filePath, const SceneLoadOptions& options) {
    clear();

    if (!m_stage) {
        m_stage = std::make_unique<USDStage>();
    }

    if (!m_stage->load(filePath, options.loadPayloads)) {
        usd_vk::Logger::error("Scene::load: Failed to open USD stage '{}'", filePath);
        return false;
    }

    m_filePath = filePath;
    m_loadOptions = options;
    m_startTimeCode = m_stage->getStartTimeCode();
    m_endTimeCode = m_stage->getEndTimeCode();
    m_fps = m_stage->getTimeCodesPerSecond();
    m_currentTimeCode = options.initialTimeCode.value_or(m_startTimeCode);

    if (!extractSceneAtTimeCode(m_currentTimeCode)) {
        usd_vk::Logger::error("Scene::load: Failed to extract scene data from '{}'", filePath);
        clear();
        return false;
    }

    m_loaded = true;
    ++m_geometryRevision;
    ++m_transformRevision;
    ++m_lightRevision;
    ++m_revision;

    usd_vk::Logger::info("Scene loaded '{}': {} meshes ({} prototypes, {} instances), {} materials, {} lights, {} "
                         "cameras, {} skeletons, {} volumes (timeCode={})",
                         m_filePath, m_meshes.size(), m_prototypes.size(), m_instances.size(), m_materials.size(),
                         m_lights.size(), m_cameras.size(), m_skeletons.size(), m_volumes.size(), m_currentTimeCode);
    return true;
}

bool Scene::setVariantSelection(const std::string& primPath, const std::string& variantSet,
                                const std::string& variantName) {
    if (!m_loaded || !m_stage || !m_stage->isValid()) {
        return false;
    }

    if (!m_stage->setVariantSelection(primPath, variantSet, variantName)) {
        return false;
    }

    if (!extractSceneAtTimeCode(m_currentTimeCode)) {
        m_loaded = false;
        ++m_geometryRevision;
        ++m_dynamicVertexRevision;
        ++m_transformRevision;
        ++m_lightRevision;
        ++m_revision;
        return false;
    }

    ++m_geometryRevision;
    ++m_transformRevision;
    ++m_lightRevision;
    ++m_revision;
    return true;
}

bool Scene::setPayloadsLoaded(bool loaded) {
    if (!m_loaded || !m_stage || !m_stage->isValid()) {
        return false;
    }

    const bool ok = loaded ? m_stage->loadPayloads() : m_stage->unloadPayloads();
    if (!ok) {
        return false;
    }

    if (!extractSceneAtTimeCode(m_currentTimeCode)) {
        m_loaded = false;
        ++m_geometryRevision;
        ++m_dynamicVertexRevision;
        ++m_transformRevision;
        ++m_lightRevision;
        ++m_revision;
        return false;
    }

    ++m_geometryRevision;
    ++m_transformRevision;
    ++m_lightRevision;
    ++m_revision;
    return true;
}

bool Scene::arePayloadsLoaded() const {
    return m_stage && m_stage->arePayloadsLoaded();
}

const MeshData* Scene::findMeshByPath(const std::string& primPath) const {
    for (const auto& m : m_meshes) {
        if (m.primPath == primPath) {
            return &m;
        }
    }
    return nullptr;
}

const UsdMaterialData* Scene::findMaterialByPath(const std::string& primPath) const {
    for (const auto& mat : m_materials) {
        if (mat.primPath == primPath) {
            return &mat;
        }
    }
    return nullptr;
}

const SceneLight* Scene::findLightByPath(const std::string& primPath) const {
    for (const auto& light : m_lights) {
        if (light.primPath == primPath) {
            return &light;
        }
    }
    return nullptr;
}

const SceneCamera* Scene::findCameraByPath(const std::string& primPath) const {
    for (const auto& cam : m_cameras) {
        if (cam.primPath == primPath) {
            return &cam;
        }
    }
    return nullptr;
}

const SceneCamera* Scene::findCameraByPathOrName(const std::string& pathOrName) const {
    if (pathOrName.empty()) {
        return nullptr;
    }

    // 1. Exact prim path match
    for (const auto& cam : m_cameras) {
        if (cam.primPath == pathOrName) {
            return &cam;
        }
    }
    // 2. Exact prim name match
    for (const auto& cam : m_cameras) {
        if (cam.name == pathOrName) {
            return &cam;
        }
    }
    // 3. Exact path suffix match (e.g. "cameras/shot_cam" -> "/root/cameras/shot_cam")
    const std::string slashSuffix = (pathOrName.front() == '/') ? pathOrName : ("/" + pathOrName);
    for (const auto& cam : m_cameras) {
        if (endsWithString(cam.primPath, slashSuffix)) {
            return &cam;
        }
    }
    // 4. Case-insensitive path / name / suffix match
    const std::string lowerQuery = toLowerAsciiScene(pathOrName);
    const std::string lowerSlashSuffix = toLowerAsciiScene(slashSuffix);
    for (const auto& cam : m_cameras) {
        const std::string lowerPath = toLowerAsciiScene(cam.primPath);
        const std::string lowerName = toLowerAsciiScene(cam.name);
        if (lowerPath == lowerQuery || lowerName == lowerQuery || endsWithString(lowerPath, lowerSlashSuffix)) {
            return &cam;
        }
    }
    return nullptr;
}

const SceneVolume* Scene::findVolumeByPath(const std::string& primPath) const {
    for (const auto& vol : m_volumes) {
        if (vol.primPath == primPath) {
            return &vol;
        }
    }
    return nullptr;
}

bool Scene::setPrimVisible(const std::string& primPath, bool visible) {
    if (!m_loaded || !m_impl) {
        return false;
    }
    const auto it = m_impl->hierarchyPathToIndex.find(primPath);
    if (it == m_impl->hierarchyPathToIndex.end()) {
        return false;
    }

    const size_t idx = static_cast<size_t>(it->second);
    if (idx >= m_impl->hierarchyLocalVisible.size()) {
        return false;
    }

    m_impl->hierarchyLocalVisible[idx] = visible;
    if (idx < m_impl->hierarchyGlimpseHidden.size()) {
        m_impl->hierarchyGlimpseHidden[idx] = false;
    }
    m_impl->primVisibilityOverrides[primPath] = visible;

    bool anyLightVisChanged = false;
    bool anyNonLightVisChanged = false;
    if (refreshHierarchyVisibility(&anyLightVisChanged, &anyNonLightVisChanged)) {
        if (anyNonLightVisChanged) {
            // Flush stale resting prevTransform BEFORE bumping m_transformRevision so toggling
            // visibility on a paused frame never resurrects pre-pause motion vectors on GPU,
            // without suppressing live dynamic vertex motion during active playback.
            (void)clearTransformMotionHistory(/*suppressDynamicVertexMotion=*/false);
            recomputeSceneBounds();
            ++m_transformRevision;
        }
        if (anyLightVisChanged) {
            ++m_lightRevision;
        }
        ++m_revision;
    }
    return true;
}

bool Scene::clearTransformMotionHistory(bool suppressDynamicVertexMotion) {
    if (suppressDynamicVertexMotion) {
        m_dynamicVertexMotionSuppressed = true;
    }
    if (!m_hasPendingTransformVelocity) {
        return false;
    }
    bool anyCleared = false;
    for (auto& inst : m_instances) {
        if (matricesDiffer(inst.prevTransform, inst.transform)) {
            inst.prevTransform = inst.transform;
            anyCleared = true;
        }
    }
    m_hasPendingTransformVelocity = false;
    return anyCleared;
}

bool Scene::isPrimVisible(const std::string& primPath) const {
    if (!m_impl) {
        return false;
    }
    const auto it = m_impl->hierarchyPathToIndex.find(primPath);
    if (it == m_impl->hierarchyPathToIndex.end()) {
        return false;
    }
    const size_t idx = static_cast<size_t>(it->second);
    return (idx < m_hierarchy.size()) ? m_hierarchy[idx].visible : false;
}

bool Scene::refreshHierarchyVisibility(bool* outAnyLightVisChanged, bool* outAnyNonLightVisChanged) {
    if (outAnyLightVisChanged) {
        *outAnyLightVisChanged = false;
    }
    if (outAnyNonLightVisChanged) {
        *outAnyNonLightVisChanged = false;
    }
    if (!m_impl) {
        return false;
    }

    bool anyChanged = false;
    bool anyMeshOrVolVisChanged = false;
    bool anyLightVisChanged = false;
    std::vector<uint8_t> subtreeVisible(m_hierarchy.size(), 1u);
    for (size_t i = 0; i < m_hierarchy.size() && i < m_impl->hierarchyLocalVisible.size(); ++i) {
        SceneHierarchyNode& node = m_hierarchy[i];
        const bool parentVis = (node.parentIndex >= 0 && static_cast<size_t>(node.parentIndex) < subtreeVisible.size())
                                   ? (subtreeVisible[static_cast<size_t>(node.parentIndex)] != 0u)
                                   : true;
        const bool nodeSubtreeVis = parentVis && m_impl->hierarchyLocalVisible[i];
        subtreeVisible[i] = nodeSubtreeVis ? 1u : 0u;
        const bool leafGlimpseHidden = (i < m_impl->hierarchyGlimpseHidden.size()) && m_impl->hierarchyGlimpseHidden[i];
        const bool effectiveVis = nodeSubtreeVis && !leafGlimpseHidden;
        if (node.visible != effectiveVis) {
            node.visible = effectiveVis;
            anyChanged = true;
        }

        for (uint32_t mIdx : node.meshIndices) {
            if (mIdx < m_meshes.size() && m_meshes[mIdx].visible != effectiveVis) {
                m_meshes[mIdx].visible = effectiveVis;
                anyChanged = true;
                anyMeshOrVolVisChanged = true;
            }
            if (mIdx < m_instances.size() && m_instances[mIdx].visible != effectiveVis) {
                m_instances[mIdx].visible = effectiveVis;
                anyChanged = true;
                anyMeshOrVolVisChanged = true;
            }
        }
    }

    for (auto& vol : m_volumes) {
        const auto it = m_impl->hierarchyPathToIndex.find(vol.primPath);
        if (it != m_impl->hierarchyPathToIndex.end()) {
            const size_t idx = static_cast<size_t>(it->second);
            if (idx < m_hierarchy.size() && vol.visible != m_hierarchy[idx].visible) {
                vol.visible = m_hierarchy[idx].visible;
                anyChanged = true;
                anyMeshOrVolVisChanged = true;
            }
        }
    }

    for (auto& light : m_lights) {
        const auto it = m_impl->hierarchyPathToIndex.find(light.primPath);
        if (it != m_impl->hierarchyPathToIndex.end()) {
            const size_t idx = static_cast<size_t>(it->second);
            if (idx < m_hierarchy.size() && light.visible != m_hierarchy[idx].visible) {
                light.visible = m_hierarchy[idx].visible;
                anyChanged = true;
                anyLightVisChanged = true;
            }
        }
    }

    if (outAnyLightVisChanged) {
        *outAnyLightVisChanged = anyLightVisChanged;
    }
    if (outAnyNonLightVisChanged) {
        *outAnyNonLightVisChanged = anyMeshOrVolVisChanged || (anyChanged && !anyLightVisChanged);
    }

    return anyChanged;
}

void Scene::setGpuSkinningEnabled(bool enabled) {
    if (m_gpuSkinningEnabled == enabled) {
        return;
    }
    m_gpuSkinningEnabled = enabled;

    if (!m_loaded || m_gpuSkinnedMeshes.empty()) {
        return;
    }

    if (m_gpuSkinningEnabled) {
        restoreRestPoseForSkinnedMeshes();
    } else {
        applyCpuSkinningAtTimeCode(m_currentTimeCode);
    }

    recomputeSceneBounds();
    ++m_geometryRevision;
    ++m_transformRevision;
    ++m_revision;
}

void Scene::restoreRestPoseForSkinnedMeshes() {
    for (const auto& gpuData : m_gpuSkinnedMeshes) {
        if (gpuData.meshIndex >= m_meshes.size() || gpuData.prototypeId < 0 ||
            static_cast<size_t>(gpuData.prototypeId) >= m_prototypes.size()) {
            continue;
        }

        MeshData& md = m_meshes[gpuData.meshIndex];
        Mesh& proto = m_prototypes[static_cast<size_t>(gpuData.prototypeId)];

        md.vertices = gpuData.restPositions;
        md.normals = gpuData.restNormals;
        md.tangents = gpuData.restTangents;

        proto.getVerticesMutable() = gpuData.restPositions;
        proto.setNormals(gpuData.restNormals);
        proto.setTangents(gpuData.restTangents);
        proto.computeBounds();

        md.localBounds = proto.getLocalBounds();
        md.worldBounds = transformBounds(md.localBounds, md.transform);
        if (gpuData.meshIndex < m_instances.size()) {
            m_instances[gpuData.meshIndex].worldBounds = md.worldBounds;
        }
    }
}

void Scene::applyCpuSkinningAtTimeCode(double timeCode) {
    if (!m_impl) {
        return;
    }

    const pxr::UsdTimeCode tc(timeCode);
    for (const auto& smb : m_impl->skinnedMeshBindings) {
        if (smb.skeletonIndex >= m_impl->skeletonBindings.size() || smb.meshIndex >= m_meshes.size() ||
            smb.prototypeId < 0 || static_cast<size_t>(smb.prototypeId) >= m_prototypes.size()) {
            continue;
        }
        const auto& skelBinding = m_impl->skeletonBindings[smb.skeletonIndex];
        pxr::VtMatrix4dArray skinXforms;
        if (!skelBinding.skelQuery.ComputeSkinningTransforms(&skinXforms, tc) || skinXforms.empty()) {
            continue;
        }

        pxr::VtVec3fArray skinnedPts = smb.restPoints;
        if (smb.skinningQuery.ComputeSkinnedPoints(skinXforms, &skinnedPts, tc)) {
            auto& md = m_meshes[smb.meshIndex];
            auto& proto = m_prototypes[static_cast<size_t>(smb.prototypeId)];
            const auto& ptMap = proto.getOriginalPointIndices();
            for (size_t v = 0; v < md.vertices.size() && v < ptMap.size(); ++v) {
                const uint32_t origIdx = ptMap[v];
                if (origIdx < skinnedPts.size()) {
                    const pxr::GfVec3f& p = skinnedPts[origIdx];
                    md.vertices[v] = glm::vec3(p[0], p[1], p[2]);
                }
            }
            proto.getVerticesMutable() = md.vertices;

            bool normalsUpdated = false;
            if (smb.hasRestNormals) {
                pxr::VtVec3fArray skinnedNormals = smb.restNormals;
                if (smb.skinningQuery.ComputeSkinnedNormals(skinXforms, &skinnedNormals, tc)) {
                    for (size_t v = 0; v < md.normals.size() && v < ptMap.size(); ++v) {
                        const uint32_t origIdx = ptMap[v];
                        if (origIdx < skinnedNormals.size()) {
                            const pxr::GfVec3f& n = skinnedNormals[origIdx];
                            glm::vec3 nv(n[0], n[1], n[2]);
                            const float len = glm::length(nv);
                            md.normals[v] = (len > 1e-6f) ? (nv / len) : glm::vec3(0.0f, 1.0f, 0.0f);
                        }
                    }
                    proto.setNormals(md.normals);
                    normalsUpdated = true;
                }
            }
            if (!normalsUpdated) {
                proto.computeNormals();
                md.normals = proto.getNormals();
            }
            proto.computeTangents();
            md.tangents = proto.getTangents();
            proto.computeBounds();
            md.localBounds = proto.getLocalBounds();
            md.worldBounds = transformBounds(md.localBounds, md.transform);
            if (smb.meshIndex < m_instances.size()) {
                m_instances[smb.meshIndex].worldBounds = md.worldBounds;
            }
        }
    }
}

bool Scene::extractSceneAtTimeCode(double timeCode) {
    if (!m_stage || !m_stage->isValid()) {
        return false;
    }

    pxr::UsdStageRefPtr rawStage = USDStageInternal::getRawStage(*m_stage);
    if (!rawStage) {
        return false;
    }

    m_meshes.clear();
    m_prototypes.clear();
    m_instances.clear();
    m_materials.clear();
    m_lights.clear();
    m_cameras.clear();
    m_skeletons.clear();
    m_volumes.clear();
    m_hierarchy.clear();
    m_variantSets.clear();
    m_skeletonInspectors.clear();
    m_gpuSkinnedMeshes.clear();
    m_dynamicPrototypeIds.clear();
    m_dirtyDynamicPrototypeIds.clear();
    m_prototypeVertexRevisions.clear();
    m_embeddedAssets.clear();
    m_impl->clearBindings();

    m_shadowExcludeGroupCount = 0;
    m_totalCurveVertexCount = 0;
    m_totalCurveSegmentCount = 0;
    m_hasPendingTransformVelocity = false;
    m_dynamicVertexMotionSuppressed = false;

    const pxr::UsdTimeCode tc(timeCode);
    m_impl->stageRootTransform = m_stage->getStageRootTransform();
    m_impl->metersPerUnit = m_stage->getMetersPerUnit();
    m_impl->stageUpIsZ = (m_stage->getUpAxis() == "Z");
    const glm::mat4& stageRoot = m_impl->stageRootTransform;

    pxr::UsdGeomXformCache xformCache(tc);
    MaterialBindingCaches materialBindingCaches;

    // Deduplicated material cache: material prim path -> index in m_materials
    std::unordered_map<std::string, int32_t> materialPathToIndex;

    auto resolveOrAddMaterial = [&](const pxr::UsdPrim& prim, const pxr::UsdPrim& stopAtPrim =
                                                                  pxr::UsdPrim()) -> std::pair<int32_t, std::string> {
        const pxr::UsdShadeMaterial boundMat =
            MaterialExtractor::computeBoundMaterial(prim, &materialBindingCaches, m_loadOptions.materialPurposeMode);
        if (!boundMat || !boundMat.GetPrim().IsValid()) {
            return {-1, {}};
        }

        const std::string matPath = boundMat.GetPrim().GetPath().GetString();
        int32_t baseIdx = -1;
        if (auto it = materialPathToIndex.find(matPath); it != materialPathToIndex.end()) {
            baseIdx = it->second;
        } else {
            baseIdx = static_cast<int32_t>(m_materials.size());
            UsdMaterialData matData = MaterialExtractor::extract(boundMat, tc);
            cacheMaterialEmbeddedAssets(matData, m_embeddedAssets);
            m_materials.push_back(std::move(matData));
            materialPathToIndex.emplace(matPath, baseIdx);
        }

        // Honor explicit transparent-shell primvars (primvars:glimpse:mode:shadow="transparent" +
        // partial primvars:displayOpacity < 1) when a gprim shares an opaque glossy dielectric
        // UsdPreviewSurface that omitted inputs:opacity (e.g. outer clear cornea/resin eye shells
        // over an inner eye/pupil). Check material eligibility BEFORE querying USD primvars.
        if (baseIdx >= 0 && static_cast<size_t>(baseIdx) < m_materials.size()) {
            const UsdMaterialData& baseMat = m_materials[static_cast<size_t>(baseIdx)];
            const bool isGlossyDielectric = !baseMat.roughnessTexture.empty() || baseMat.specularRoughness < 0.35f;
            const bool isOpaqueDielectricPreview =
                (baseMat.sourceType == UsdMaterialSourceType::UsdPreviewSurface) && !baseMat.isDielectricGlass &&
                !baseMat.isBacklitTranslucent && !baseMat.isAlphaCutout && baseMat.opacityTexture.empty() &&
                baseMat.geometryOpacity >= 0.999f &&
                (!baseMat.metallicTexture.empty() || baseMat.baseMetalness < 0.1f) && isGlossyDielectric;
            float shellOpacity = 1.0f;
            if (isOpaqueDielectricPreview && hasTransparentShellPrimvars(prim, tc, shellOpacity, stopAtPrim)) {
                const long long opacityBucket =
                    std::llround(static_cast<double>(std::clamp(shellOpacity, 0.0f, 1.0f)) * 100.0);
                const std::string shellPrimPath =
                    baseMat.primPath + "#transparentShell_" + std::to_string(opacityBucket);
                if (auto sIt = materialPathToIndex.find(shellPrimPath); sIt != materialPathToIndex.end()) {
                    return {sIt->second, shellPrimPath};
                }
                UsdMaterialData shellMat = baseMat;
                shellMat.name = baseMat.name + "_transparentShell";
                shellMat.primPath = shellPrimPath;
                shellMat.isDielectricGlass = true;
                shellMat.isBacklitTranslucent = false;
                shellMat.isAlphaCutout = false;
                shellMat.geometryThinWalled = false;
                shellMat.transmissionWeight = 1.0f;
                if (baseMat.metallicTexture.empty()) {
                    shellMat.baseMetalness = 0.0f;
                }
                // Modulate glass transmission tint by authored displayOpacity so low-opacity corneas stay
                // crystal-clear while higher-opacity smoked resin/glass buttons (e.g. 0.84) preserve deep dark richness.
                const float transTint = std::clamp(1.0f - 0.82f * std::clamp(shellOpacity, 0.0f, 1.0f), 0.18f, 1.0f);
                shellMat.transmissionColor = glm::vec3(transTint);
                shellMat.specularIOR = std::max(baseMat.specularIOR, 1.48f);
                shellMat.iorTexture.clear();
                shellMat.iorTextureInfo = UsdTextureInfo{};
                shellMat.fuzzWeight = 0.0f;
                const int32_t shellIdx = static_cast<int32_t>(m_materials.size());
                m_materials.push_back(std::move(shellMat));
                materialPathToIndex.emplace(shellPrimPath, shellIdx);
                return {shellIdx, shellPrimPath};
            }
        }

        return {baseIdx, matPath};
    };

    auto resolvePreferredUvPrimvar = [&](const pxr::UsdPrim& bindingPrim,
                                         const pxr::UsdPrim& stopAtPrim = pxr::UsdPrim()) -> std::string {
        if (!bindingPrim.IsValid()) {
            return {};
        }
        const int32_t matIdx = resolveOrAddMaterial(bindingPrim, stopAtPrim).first;
        if (matIdx >= 0 && static_cast<size_t>(matIdx) < m_materials.size() &&
            !m_materials[static_cast<size_t>(matIdx)].uvPrimvarName.empty()) {
            return m_materials[static_cast<size_t>(matIdx)].uvPrimvarName;
        }
        const pxr::UsdGeomImageable img(bindingPrim);
        const std::vector<pxr::UsdGeomSubset> subsets =
            pxr::UsdGeomSubset::GetGeomSubsets(img, pxr::UsdGeomTokens->face, pxr::UsdShadeTokens->materialBind);
        for (const auto& s : subsets) {
            const int32_t sIdx = resolveOrAddMaterial(s.GetPrim(), stopAtPrim).first;
            if (sIdx >= 0 && static_cast<size_t>(sIdx) < m_materials.size() &&
                !m_materials[static_cast<size_t>(sIdx)].uvPrimvarName.empty()) {
                return m_materials[static_cast<size_t>(sIdx)].uvPrimvarName;
            }
        }
        return {};
    };

    // Lightweight BasisCurves pre-pass to compute global curve segment counts & budget plan
    // WITHOUT reading/tessellating control points (prevents OOM on multi-GB fur caches like ALab).
    struct CurveBudgetPlan {
        bool useRibbon = false;
        uint32_t radialSegments = 6;
        uint32_t subdivisionsPerSegment = 4;
        uint32_t strandStride = 1;
        uint64_t totalCurves = 0;
        uint64_t totalSegments = 0;
        uint64_t globalVertexBudget = 0;
        uint64_t emittedVertices = 0;
        uint32_t curvePrimCount = 0;
    };
    CurveBudgetPlan curvePlan;
    curvePlan.globalVertexBudget = m_loadOptions.maxCurveVerticesBudget;
    {
        std::unordered_set<std::string> countedCurveProtos;
        auto countCurveProto = [&](const pxr::UsdPrim& curvePrim) {
            const std::string key = curvePrim.GetPath().GetString();
            if (!countedCurveProtos.insert(key).second) {
                return;
            }
            uint64_t cCount = 0;
            uint64_t sCount = 0;
            if (MeshExtractor::estimateBasisCurvesStats(pxr::UsdGeomBasisCurves(curvePrim), tc, cCount, sCount)) {
                curvePlan.totalCurves += cCount;
                curvePlan.totalSegments += sCount;
                ++curvePlan.curvePrimCount;
            }
        };

        pxr::UsdPrimRange scanRange = rawStage->Traverse();
        for (auto sIt = scanRange.begin(); sIt != scanRange.end(); ++sIt) {
            const pxr::UsdPrim& p = *sIt;
            if (!isPrimVisibleAndRenderable(p, tc, m_loadOptions.purposeMode)) {
                sIt.PruneChildren();
                continue;
            }
            if (p.IsInstance()) {
                pxr::UsdPrimRange pr(p, pxr::UsdTraverseInstanceProxies());
                for (auto pi = pr.begin(); pi != pr.end(); ++pi) {
                    if (*pi == p) {
                        continue;
                    }
                    if (!isPrimVisibleAndRenderable(*pi, tc, m_loadOptions.purposeMode)) {
                        pi.PruneChildren();
                        continue;
                    }
                    if (pi->IsA<pxr::UsdGeomBasisCurves>()) {
                        if (isHiddenByRendererVisibilityPrimvars(*pi, tc)) {
                            continue;
                        }
                        const pxr::UsdPrim protoP = pi->GetPrimInPrototype();
                        countCurveProto(protoP.IsValid() ? protoP : *pi);
                    }
                }
                sIt.PruneChildren();
                continue;
            }
            if (p.IsA<pxr::UsdGeomPointInstancer>()) {
                const pxr::UsdGeomPointInstancer instancer(p);
                pxr::SdfPathVector protoTargets;
                instancer.GetPrototypesRel().GetTargets(&protoTargets);
                for (const auto& targetPath : protoTargets) {
                    const pxr::UsdPrim protoRoot = rawStage->GetPrimAtPath(targetPath);
                    if (!protoRoot.IsValid()) {
                        continue;
                    }
                    pxr::UsdPrimRange pr(protoRoot, pxr::UsdTraverseInstanceProxies());
                    for (auto pi = pr.begin(); pi != pr.end(); ++pi) {
                        if (!isProtoSubtreePrimRenderable(*pi, protoRoot, tc, m_loadOptions.purposeMode)) {
                            pi.PruneChildren();
                            continue;
                        }
                        if (pi->IsA<pxr::UsdGeomBasisCurves>()) {
                            if (isHiddenByRendererVisibilityPrimvars(*pi, tc, protoRoot, p)) {
                                continue;
                            }
                            const pxr::UsdPrim src = pi->IsInstanceProxy() && pi->GetPrimInPrototype().IsValid()
                                                         ? pi->GetPrimInPrototype()
                                                         : *pi;
                            countCurveProto(src);
                        }
                    }
                }
                sIt.PruneChildren();
                continue;
            }
            if (p.IsA<pxr::UsdGeomBasisCurves>()) {
                if (isHiddenByRendererVisibilityPrimvars(p, tc)) {
                    continue;
                }
                countCurveProto(p);
            }
        }

        m_totalCurveSegmentCount = curvePlan.totalSegments;

        if (curvePlan.totalSegments > 0) {
            constexpr uint64_t kAutoRibbonSegmentThreshold = 20000u;
            const uint64_t budget = curvePlan.globalVertexBudget;
            const uint64_t estTubularFull =
                7u * (4u * curvePlan.totalSegments + curvePlan.totalCurves) + 2u * curvePlan.totalCurves;
            const uint64_t estTubularLean =
                5u * (curvePlan.totalSegments + curvePlan.totalCurves) + 2u * curvePlan.totalCurves;
            const uint64_t estRibbonSubdiv2 = 2u * (2u * curvePlan.totalSegments + curvePlan.totalCurves);
            const uint64_t estRibbonSubdiv1 = 2u * (curvePlan.totalSegments + curvePlan.totalCurves);

            auto configureRibbonForBudget = [&]() {
                curvePlan.useRibbon = true;
                if (budget == 0 || estRibbonSubdiv2 <= budget) {
                    curvePlan.subdivisionsPerSegment = 2u;
                    curvePlan.strandStride = 1u;
                } else if (estRibbonSubdiv1 <= budget) {
                    curvePlan.subdivisionsPerSegment = 1u;
                    curvePlan.strandStride = 1u;
                } else {
                    curvePlan.subdivisionsPerSegment = 1u;
                    const uint64_t stride = (estRibbonSubdiv1 + budget - 1u) / budget;
                    curvePlan.strandStride = static_cast<uint32_t>(std::max<uint64_t>(stride, 2u));
                }
            };

            switch (m_loadOptions.curveMode) {
            case CurveTessellationMode::Auto:
                if (curvePlan.totalSegments <= kAutoRibbonSegmentThreshold &&
                    (budget == 0 || estTubularFull <= budget)) {
                    curvePlan.useRibbon = false;
                    curvePlan.radialSegments = 6u;
                    curvePlan.subdivisionsPerSegment = 4u;
                    curvePlan.strandStride = 1u;
                } else {
                    configureRibbonForBudget();
                }
                break;
            case CurveTessellationMode::Ribbon: configureRibbonForBudget(); break;
            case CurveTessellationMode::Tubular:
                if (budget == 0 || estTubularFull <= budget) {
                    curvePlan.useRibbon = false;
                    curvePlan.radialSegments = 6u;
                    curvePlan.subdivisionsPerSegment = 4u;
                    curvePlan.strandStride = 1u;
                } else if (estTubularLean <= budget) {
                    curvePlan.useRibbon = false;
                    curvePlan.radialSegments = 4u;
                    curvePlan.subdivisionsPerSegment = 1u;
                    curvePlan.strandStride = 1u;
                } else {
                    usd_vk::Logger::warn(
                        "Scene: Tubular BasisCurves estimate ({} verts) exceeds maxCurveVerticesBudget ({}); "
                        "falling back to strided Ribbon tessellation to prevent OOM",
                        estTubularLean, budget);
                    configureRibbonForBudget();
                }
                break;
            }
        }
    }

    // Pre-pass: discover UsdSkelRoot prims and index bound skinned mesh paths BEFORE mesh extraction
    // so time-sampled vertex cache tracking never double-updates UsdSkel-deformed meshes.
    std::unordered_map<std::string, std::pair<uint32_t, pxr::UsdSkelSkinningQuery>> skinnedMeshLookup;
    std::unordered_map<std::string, uint32_t> skeletonPathToIndex;

    // Deduplicated prototype geometry cache: prototype key -> prototypeId
    std::unordered_map<std::string, int32_t> protoPathToId;

    auto getOrExtractPrototype = [&](const pxr::UsdGeomMesh& usdMesh, const pxr::UsdPrim& bindingPrim,
                                     const pxr::UsdPrim& stopAtPrim = pxr::UsdPrim()) -> int32_t {
        const pxr::UsdPrim matPrim = bindingPrim.IsValid() ? bindingPrim : usdMesh.GetPrim();
        const std::string preferredUv = resolvePreferredUvPrimvar(matPrim, stopAtPrim);
        const std::string rawPath = usdMesh.GetPrim().GetPath().GetString();
        std::string key = preferredUv.empty() ? rawPath : (rawPath + "|uv:" + preferredUv);
        if (stopAtPrim.IsValid()) {
            key += "|stop:" + stopAtPrim.GetPath().GetString();
        }

        auto it = protoPathToId.find(key);
        if (it != protoPathToId.end()) {
            return it->second;
        }

        Mesh protoMesh;
        auto boundedMatResolver = [&](const pxr::UsdPrim& p) { return resolveOrAddMaterial(p, stopAtPrim); };
        if (!MeshExtractor::extract(usdMesh, protoMesh, tc, boundedMatResolver, bindingPrim, preferredUv)) {
            return -1;
        }

        const int32_t protoId = static_cast<int32_t>(m_prototypes.size());
        protoMesh.setPrototypeId(protoId);
        protoMesh.setPrototypePath(rawPath);
        m_prototypes.push_back(std::move(protoMesh));
        protoPathToId.emplace(key, protoId);

        // Register time-sampled non-skinned UsdGeomMesh caches (e.g. ALab geocache / CharFxCaches)
        const std::string bindingPathStr = matPrim.GetPath().GetString();
        if (skinnedMeshLookup.find(bindingPathStr) == skinnedMeshLookup.end()) {
            const bool pointsVary = usdMesh.GetPointsAttr().ValueMightBeTimeVarying();
            const bool topoVary = usdMesh.GetFaceVertexCountsAttr().ValueMightBeTimeVarying() ||
                                  usdMesh.GetFaceVertexIndicesAttr().ValueMightBeTimeVarying();
            bool normalsVary = false;
            bool normalsVertexAligned = false;
            bool normalsFromPrimvar = false;

            const pxr::UsdGeomPrimvarsAPI pvApi(usdMesh);
            const pxr::UsdGeomPrimvar npv = pvApi.GetPrimvar(pxr::TfToken("normals"));
            if (npv && npv.HasValue()) {
                normalsVary = npv.ValueMightBeTimeVarying();
                normalsFromPrimvar = true;
                const pxr::TfToken interp = npv.GetInterpolation();
                normalsVertexAligned = (interp == pxr::UsdGeomTokens->vertex || interp == pxr::UsdGeomTokens->varying);
            } else if (usdMesh.GetNormalsAttr().IsValid() && usdMesh.GetNormalsAttr().HasValue()) {
                normalsVary = usdMesh.GetNormalsAttr().ValueMightBeTimeVarying();
                normalsFromPrimvar = false;
                const pxr::TfToken interp = usdMesh.GetNormalsInterpolation();
                normalsVertexAligned = (interp == pxr::UsdGeomTokens->vertex || interp == pxr::UsdGeomTokens->varying);
            }

            if (pointsVary || topoVary || normalsVary) {
                if (!topoVary) {
                    m_prototypes[static_cast<size_t>(protoId)].setIsDynamicGeometry(true);
                    m_dynamicPrototypeIds.push_back(static_cast<uint32_t>(protoId));
                }

                const pxr::UsdPrim addressableGeom = usdMesh.GetPrim().IsInPrototype() ? matPrim : usdMesh.GetPrim();
                Impl::TimeSampledMeshPrototype ts;
                ts.prototypeId = protoId;
                ts.geomPrimPath = addressableGeom.GetPath();
                ts.bindingPrimPath = matPrim.GetPath();
                ts.preferredUvPrimvar = preferredUv;
                ts.topologyTimeVarying = topoVary;
                ts.normalsTimeVarying = normalsVary;
                ts.normalsVertexAligned = normalsVertexAligned;
                ts.normalsFromPrimvar = normalsFromPrimvar;
                m_impl->protoIdToTimeSampledMeshIdx.emplace(protoId, m_impl->timeSampledMeshes.size());
                m_impl->timeSampledMeshes.push_back(std::move(ts));
            }
        }

        return protoId;
    };

    auto getOrExtractCurvesPrototype = [&](const pxr::UsdGeomBasisCurves& usdCurves, const pxr::UsdPrim& bindingPrim,
                                           float localToWorldScale,
                                           const pxr::UsdPrim& stopAtPrim = pxr::UsdPrim()) -> int32_t {
        const pxr::UsdPrim matPrim = bindingPrim.IsValid() ? bindingPrim : usdCurves.GetPrim();
        const std::string preferredUv = resolvePreferredUvPrimvar(matPrim, stopAtPrim);
        const std::string rawPath = usdCurves.GetPrim().GetPath().GetString();
        std::string key = preferredUv.empty() ? rawPath : (rawPath + "|uv:" + preferredUv);
        if (stopAtPrim.IsValid()) {
            key += "|stop:" + stopAtPrim.GetPath().GetString();
        }

        auto it = protoPathToId.find(key);
        if (it != protoPathToId.end()) {
            return it->second;
        }

        const uint64_t budget = curvePlan.globalVertexBudget;
        uint64_t remainingBudget = 0;
        if (budget > 0) {
            if (curvePlan.emittedVertices >= budget) {
                return -1;
            }
            remainingBudget = budget - curvePlan.emittedVertices;
        }

        const bool countsVary = usdCurves.GetCurveVertexCountsAttr().ValueMightBeTimeVarying();
        const bool curvesVary = usdCurves.GetPointsAttr().ValueMightBeTimeVarying() || countsVary ||
                                usdCurves.GetWidthsAttr().ValueMightBeTimeVarying();

        Mesh protoMesh;
        std::vector<uint8_t> keptStrandMask;
        std::vector<uint8_t>* keptMaskOut = curvesVary ? &keptStrandMask : nullptr;
        auto boundedMatResolver = [&](const pxr::UsdPrim& p) { return resolveOrAddMaterial(p, stopAtPrim); };
        bool ok = false;
        if (curvePlan.useRibbon) {
            ok = MeshExtractor::extractBasisCurvesRibbon(
                usdCurves, protoMesh, tc, boundedMatResolver, bindingPrim, curvePlan.subdivisionsPerSegment,
                curvePlan.strandStride, false, remainingBudget, preferredUv, localToWorldScale, nullptr, keptMaskOut);
        } else {
            ok = MeshExtractor::extractBasisCurves(usdCurves, protoMesh, tc, boundedMatResolver, bindingPrim,
                                                   curvePlan.radialSegments, curvePlan.subdivisionsPerSegment,
                                                   preferredUv, localToWorldScale, nullptr, keptMaskOut);
        }
        if (!ok) {
            return -1;
        }

        curvePlan.emittedVertices += protoMesh.getVertexCount();
        m_totalCurveVertexCount = curvePlan.emittedVertices;

        const int32_t protoId = static_cast<int32_t>(m_prototypes.size());
        protoMesh.setPrototypeId(protoId);
        protoMesh.setPrototypePath(rawPath);
        m_prototypes.push_back(std::move(protoMesh));
        protoPathToId.emplace(key, protoId);

        if (curvesVary) {
            if (!countsVary) {
                m_prototypes[static_cast<size_t>(protoId)].setIsDynamicGeometry(true);
                m_dynamicPrototypeIds.push_back(static_cast<uint32_t>(protoId));
            }
            const pxr::UsdPrim addressableGeom = usdCurves.GetPrim().IsInPrototype() ? matPrim : usdCurves.GetPrim();
            Impl::TimeSampledCurvePrototype tsc;
            tsc.prototypeId = protoId;
            tsc.geomPrimPath = addressableGeom.GetPath();
            tsc.bindingPrimPath = matPrim.GetPath();
            tsc.preferredUvPrimvar = preferredUv;
            tsc.topologyTimeVarying = countsVary;
            tsc.useRibbon = curvePlan.useRibbon;
            tsc.radialSegments = curvePlan.radialSegments;
            tsc.subdivisionsPerSegment = curvePlan.subdivisionsPerSegment;
            tsc.strandStride = curvePlan.strandStride;
            tsc.maxVertices = remainingBudget;
            tsc.localToWorldScale = localToWorldScale;
            tsc.hasLockedStrandMask = !keptStrandMask.empty();
            tsc.lockedStrandMask = std::move(keptStrandMask);
            m_impl->protoIdToTimeSampledCurveIdx.emplace(protoId, m_impl->timeSampledCurves.size());
            m_impl->timeSampledCurves.push_back(std::move(tsc));
        }

        return protoId;
    };

    auto getOrExtractPointsPrototype = [&](const pxr::UsdGeomPoints& usdPoints, const pxr::UsdPrim& bindingPrim,
                                           const pxr::UsdPrim& stopAtPrim = pxr::UsdPrim()) -> int32_t {
        const pxr::UsdPrim matPrim = bindingPrim.IsValid() ? bindingPrim : usdPoints.GetPrim();
        std::string key = usdPoints.GetPrim().GetPath().GetString();
        if (stopAtPrim.IsValid()) {
            key += "|stop:" + stopAtPrim.GetPath().GetString();
        }
        auto it = protoPathToId.find(key);
        if (it != protoPathToId.end()) {
            return it->second;
        }

        Mesh protoMesh;
        auto boundedMatResolver = [&](const pxr::UsdPrim& p) { return resolveOrAddMaterial(p, stopAtPrim); };
        if (!MeshExtractor::extractPoints(usdPoints, protoMesh, tc, boundedMatResolver, bindingPrim)) {
            return -1;
        }

        const int32_t protoId = static_cast<int32_t>(m_prototypes.size());
        protoMesh.setPrototypeId(protoId);
        protoMesh.setPrototypePath(key);
        m_prototypes.push_back(std::move(protoMesh));
        protoPathToId.emplace(key, protoId);

        const bool ptsVary = usdPoints.GetPointsAttr().ValueMightBeTimeVarying() ||
                             usdPoints.GetWidthsAttr().ValueMightBeTimeVarying() ||
                             usdPoints.GetNormalsAttr().ValueMightBeTimeVarying() ||
                             usdPoints.GetDisplayColorAttr().ValueMightBeTimeVarying();
        if (ptsVary) {
            m_prototypes[static_cast<size_t>(protoId)].setIsDynamicGeometry(true);
            m_dynamicPrototypeIds.push_back(static_cast<uint32_t>(protoId));
            const pxr::UsdPrim addressableGeom = usdPoints.GetPrim().IsInPrototype() ? matPrim : usdPoints.GetPrim();
            Impl::TimeSampledPointsPrototype tsp;
            tsp.prototypeId = protoId;
            tsp.geomPrimPath = addressableGeom.GetPath();
            tsp.bindingPrimPath = matPrim.GetPath();
            m_impl->protoIdToTimeSampledPointsIdx.emplace(protoId, m_impl->timeSampledPoints.size());
            m_impl->timeSampledPoints.push_back(std::move(tsp));
        }

        return protoId;
    };

    std::unordered_map<std::string, std::vector<uint32_t>> primPathToMeshIndices;

    // Resolve per-proxy material & subset bindings when an instance reuses an existing prototype
    auto resolveInstanceMaterials = [&](const pxr::UsdPrim& queryPrim, const Mesh& proto, int32_t& outMatIdx,
                                        std::string& outMatPath, std::vector<SubMesh>& outSubMeshes,
                                        const pxr::UsdPrim& stopAtPrim = pxr::UsdPrim()) {
        outSubMeshes = proto.getSubMeshes();
        auto [mIdx, mPath] = resolveOrAddMaterial(queryPrim, stopAtPrim);
        outMatIdx = mIdx;
        outMatPath = std::move(mPath);

        // If the query prim itself has GeomSubsets, resolve each subset's material binding
        const pxr::UsdGeomImageable img(queryPrim);
        const std::vector<pxr::UsdGeomSubset> subsets =
            pxr::UsdGeomSubset::GetGeomSubsets(img, pxr::UsdGeomTokens->face, pxr::UsdShadeTokens->materialBind);
        if (!subsets.empty()) {
            std::unordered_map<std::string, std::pair<int32_t, std::string>> subsetMatMap;
            for (const auto& s : subsets) {
                subsetMatMap.emplace(s.GetPrim().GetName().GetString(), resolveOrAddMaterial(s.GetPrim(), stopAtPrim));
            }
            for (auto& sm : outSubMeshes) {
                auto found = subsetMatMap.find(sm.name);
                if (found != subsetMatMap.end() && found->second.first >= 0) {
                    sm.materialIndex = found->second.first;
                    sm.materialPath = found->second.second;
                } else if (outMatIdx >= 0 && sm.materialIndex < 0) {
                    sm.materialIndex = outMatIdx;
                    sm.materialPath = outMatPath;
                }
            }
        } else if (outMatIdx >= 0) {
            for (auto& sm : outSubMeshes) {
                if (sm.name == "default" || sm.materialIndex < 0) {
                    sm.materialIndex = outMatIdx;
                    sm.materialPath = outMatPath;
                }
            }
        }

        if (outMatIdx < 0 && !outSubMeshes.empty()) {
            outMatIdx = outSubMeshes[0].materialIndex;
            outMatPath = outSubMeshes[0].materialPath;
        }
    };

    auto emitMeshInstance = [&](int32_t protoId, const glm::mat4& worldTransform, const std::string& primPath,
                                const std::string& name, int32_t materialIndex, const std::string& materialPath,
                                const std::vector<SubMesh>& subMeshes, bool isInstance, bool isPointInstance,
                                int32_t instanceIndex, bool isSkinned) -> uint32_t {
        const Mesh& proto = m_prototypes[static_cast<size_t>(protoId)];
        MeshData md =
            buildMeshDataFromPrototype(proto, worldTransform, primPath, name, materialIndex, materialPath, subMeshes,
                                       m_materials, isInstance, isPointInstance, instanceIndex, isSkinned);

        const uint32_t meshIdx = static_cast<uint32_t>(m_meshes.size());

        SceneInstance inst;
        inst.prototypeId = protoId;
        inst.meshIndex = meshIdx;
        inst.materialIndex = md.materialIndex;
        inst.instanceIndex = instanceIndex;
        inst.transform = md.transform;
        inst.prevTransform = md.transform;
        inst.worldBounds = md.worldBounds;
        inst.primPath = md.primPath;
        inst.prototypePath = md.prototypePath;
        inst.isInstance = isInstance;
        inst.isPointInstance = isPointInstance;
        inst.isEmissive = md.isEmissive;
        inst.isSkinned = isSkinned;
        inst.isDynamicGeometry = md.isDynamicGeometry;
        inst.isBasisCurves = md.isBasisCurves;

        m_meshes.push_back(std::move(md));
        m_instances.push_back(std::move(inst));

        if (auto tsIt = m_impl->protoIdToTimeSampledMeshIdx.find(protoId);
            tsIt != m_impl->protoIdToTimeSampledMeshIdx.end()) {
            m_impl->timeSampledMeshes[tsIt->second].meshIndices.push_back(meshIdx);
        }
        if (auto tscIt = m_impl->protoIdToTimeSampledCurveIdx.find(protoId);
            tscIt != m_impl->protoIdToTimeSampledCurveIdx.end()) {
            m_impl->timeSampledCurves[tscIt->second].meshIndices.push_back(meshIdx);
        }
        if (auto tspIt = m_impl->protoIdToTimeSampledPointsIdx.find(protoId);
            tspIt != m_impl->protoIdToTimeSampledPointsIdx.end()) {
            m_impl->timeSampledPoints[tspIt->second].meshIndices.push_back(meshIdx);
        }
        return meshIdx;
    };

    auto registerSkinnedMesh = [&](uint32_t meshIdx, int32_t protoId, const pxr::UsdGeomMesh& restUsdMesh,
                                   const pxr::UsdPrim& meshPrim, uint32_t skelIdx,
                                   const pxr::UsdSkelSkinningQuery& sq) {
        Impl::SkinnedMeshBinding smb;
        smb.meshIndex = meshIdx;
        smb.skeletonIndex = skelIdx;
        smb.prototypeId = protoId;
        smb.meshPath = meshPrim.GetPath();
        smb.skinningQuery = sq;
        if (!restUsdMesh.GetPointsAttr().Get(&smb.restPoints, pxr::UsdTimeCode::Default()) || smb.restPoints.empty()) {
            restUsdMesh.GetPointsAttr().Get(&smb.restPoints, tc);
        }
        smb.hasRestNormals = extractRestVertexNormals(restUsdMesh, smb.restPoints.size(), tc, smb.restNormals);

        // Build GPU Compute Skinning rest geometry & 4-bone influence payload BEFORE CPU skinning mutates proto
        GpuSkinnedMeshData gpuData;
        gpuData.prototypeId = protoId;
        gpuData.meshIndex = meshIdx;
        gpuData.skeletonIndex = skelIdx;
        gpuData.primPath = meshPrim.GetPath().GetString();
        gpuData.skeletonPath = m_skeletons[skelIdx].skeletonPath;

        const Mesh& restProto = m_prototypes[static_cast<size_t>(protoId)];
        gpuData.restPositions = restProto.getVertices();
        gpuData.restNormals = restProto.getNormals();
        gpuData.restTangents = restProto.getTangents();
        gpuData.geomBindTransform = gfMatrixToGlm(sq.GetGeomBindTransform(tc));

        const size_t restPtCount = smb.restPoints.size();
        pxr::VtIntArray rawIndices;
        pxr::VtFloatArray rawWeights;
        const int numInfPerPt = std::max(sq.GetNumInfluencesPerComponent(), 1);
        const bool hasInfluences = restPtCount > 0 &&
                                   sq.ComputeVaryingJointInfluences(restPtCount, &rawIndices, &rawWeights, tc) &&
                                   rawIndices.size() == restPtCount * static_cast<size_t>(numInfPerPt) &&
                                   rawWeights.size() == restPtCount * static_cast<size_t>(numInfPerPt);

        const size_t vertCount = restProto.getVertexCount();
        const auto& ptMap = restProto.getOriginalPointIndices();
        gpuData.jointIndices.assign(vertCount, glm::uvec4(0u));
        gpuData.jointWeights.assign(vertCount, glm::vec4(1.0f, 0.0f, 0.0f, 0.0f));

        if (hasInfluences) {
            std::vector<std::pair<float, uint32_t>> infs;
            for (size_t v = 0; v < vertCount; ++v) {
                const size_t ptIdx = (v < ptMap.size()) ? static_cast<size_t>(ptMap[v]) : v;
                if (ptIdx >= restPtCount) {
                    continue;
                }
                const size_t base = ptIdx * static_cast<size_t>(numInfPerPt);
                infs.clear();
                for (int k = 0; k < numInfPerPt; ++k) {
                    const int jIdx = rawIndices[base + static_cast<size_t>(k)];
                    const float w = rawWeights[base + static_cast<size_t>(k)];
                    if (jIdx >= 0 && std::isfinite(w) && w > 0.0f) {
                        infs.emplace_back(w, static_cast<uint32_t>(jIdx));
                    }
                }
                if (infs.size() > 4) {
                    std::sort(infs.begin(), infs.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
                    infs.resize(4);
                }

                glm::uvec4 packedIdx(0u);
                glm::vec4 packedW(0.0f);
                float wSum = 0.0f;
                for (size_t k = 0; k < infs.size(); ++k) {
                    packedIdx[static_cast<glm::length_t>(k)] = infs[k].second;
                    packedW[static_cast<glm::length_t>(k)] = infs[k].first;
                    wSum += infs[k].first;
                }
                if (wSum > 1e-6f) {
                    packedW /= wSum;
                } else {
                    packedIdx = glm::uvec4(0u);
                    packedW = glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
                }
                gpuData.jointIndices[v] = packedIdx;
                gpuData.jointWeights[v] = packedW;
            }
        }

        // Populate initial animated skinning matrix palette
        pxr::VtMatrix4dArray initSkinXforms;
        if (m_impl->skeletonBindings[skelIdx].skelQuery.ComputeSkinningTransforms(&initSkinXforms, tc)) {
            gpuData.skinningMatrices = computeMeshSkinningMatrices(initSkinXforms, sq, gpuData.geomBindTransform);
        }

        smb.gpuSkinnedIndex = static_cast<uint32_t>(m_gpuSkinnedMeshes.size());
        m_gpuSkinnedMeshes.push_back(std::move(gpuData));
        m_impl->skinnedMeshBindings.push_back(std::move(smb));
    };

    auto extractLightPrim = [&](const pxr::UsdPrim& prim) {
        SceneLight light;
        light.name = prim.GetName().GetString();
        light.primPath = prim.GetPath().GetString();

        float rawWidth = 1.0f;
        float rawHeight = 1.0f;
        float rawRadius = 0.5f;
        populateLightAttributes(prim, tc, light, rawWidth, rawHeight, rawRadius);

        const glm::mat4 worldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));
        applyLightWorldTransform(light, worldXf, rawWidth, rawHeight, rawRadius, m_impl->metersPerUnit,
                                 m_impl->stageUpIsZ);
        cacheEmbeddedAssetIfNeeded(light.texturePath, m_embeddedAssets);
        cacheEmbeddedAssetIfNeeded(light.shapingIesFile, m_embeddedAssets);

        const uint32_t lightIdx = static_cast<uint32_t>(m_lights.size());
        m_lights.push_back(std::move(light));
        m_impl->lightBindings.push_back(Impl::LightBinding{lightIdx, prim.GetPath(), rawWidth, rawHeight, rawRadius});
    };

    auto extractCameraPrim = [&](const pxr::UsdPrim& prim) {
        const pxr::UsdGeomCamera usdCam(prim);
        SceneCamera cam;
        cam.name = prim.GetName().GetString();
        cam.primPath = prim.GetPath().GetString();

        const glm::mat4 worldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));
        applyCameraWorldTransform(cam, worldXf);
        populateCameraOptics(usdCam, tc, worldXf, m_impl->metersPerUnit, cam);

        const uint32_t camIdx = static_cast<uint32_t>(m_cameras.size());
        m_cameras.push_back(std::move(cam));
        m_impl->cameraBindings.push_back(Impl::CameraBinding{camIdx, prim.GetPath()});
    };

    auto extractVolumePrim = [&](const pxr::UsdPrim& prim) {
        const pxr::UsdVolVolume usdVol(prim);
        const glm::mat4 worldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));
        SceneVolume vol;
        if (!VolumeExtractor::extract(usdVol, vol, worldXf, tc)) {
            return;
        }
        bool isTimeVarying = usdVol.GetExtentAttr().ValueMightBeTimeVarying();
        if (!isTimeVarying) {
            for (const auto& [fieldKey, fieldPath] : usdVol.GetFieldPaths()) {
                (void)fieldKey;
                const pxr::UsdPrim fp = rawStage->GetPrimAtPath(fieldPath);
                if (!fp.IsValid()) {
                    continue;
                }
                for (const char* attrName : {"filePath", "fieldName", "density", "emission"}) {
                    const pxr::UsdAttribute attr = fp.GetAttribute(pxr::TfToken(attrName));
                    if (attr.IsValid() && attr.ValueMightBeTimeVarying()) {
                        isTimeVarying = true;
                        break;
                    }
                }
                if (isTimeVarying) {
                    break;
                }
            }
        }
        const uint32_t volIdx = static_cast<uint32_t>(m_volumes.size());
        m_volumes.push_back(std::move(vol));
        m_impl->volumeBindings.push_back(Impl::VolumeBinding{volIdx, prim.GetPath(), isTimeVarying});
    };

    // Populate UsdSkelRoot skeletons & bound skinned mesh lookup
    for (const pxr::UsdPrim& prim : rawStage->Traverse()) {
        if (!prim.IsA<pxr::UsdSkelRoot>()) {
            continue;
        }
        const pxr::UsdSkelRoot skelRoot(prim);
        if (!m_impl->skelCache.Populate(skelRoot, pxr::UsdTraverseInstanceProxies())) {
            continue;
        }

        std::vector<pxr::UsdSkelBinding> bindings;
        if (!m_impl->skelCache.ComputeSkelBindings(skelRoot, &bindings, pxr::UsdTraverseInstanceProxies())) {
            continue;
        }

        for (const pxr::UsdSkelBinding& binding : bindings) {
            const pxr::UsdSkelSkeleton skel = binding.GetSkeleton();
            if (!skel || !skel.GetPrim().IsValid()) {
                continue;
            }
            const pxr::UsdSkelSkeletonQuery skelQuery = m_impl->skelCache.GetSkelQuery(skel);
            if (!skelQuery.IsValid()) {
                continue;
            }

            const std::string skelPath = skel.GetPrim().GetPath().GetString();
            uint32_t skelIdx = 0;
            auto skelIt = skeletonPathToIndex.find(skelPath);
            if (skelIt == skeletonPathToIndex.end()) {
                skelIdx = static_cast<uint32_t>(m_skeletons.size());
                SkelInfo info;
                info.name = skel.GetPrim().GetName().GetString();
                info.skeletonPath = skelPath;
                info.skelRootPath = prim.GetPath().GetString();
                info.hasAnimation = skelQuery.HasBindPose() && skelQuery.GetAnimQuery().IsValid();

                const pxr::VtTokenArray jointOrder = skelQuery.GetJointOrder();
                info.jointNames.reserve(jointOrder.size());
                for (const pxr::TfToken& jTok : jointOrder) {
                    info.jointNames.push_back(jTok.GetString());
                }

                pxr::VtMatrix4dArray jointWorldXforms;
                if (skelQuery.ComputeJointWorldTransforms(&jointWorldXforms, &xformCache)) {
                    info.jointWorldTransforms.reserve(jointWorldXforms.size());
                    for (const pxr::GfMatrix4d& jm : jointWorldXforms) {
                        info.jointWorldTransforms.push_back(stageRoot * gfMatrixToGlm(jm));
                    }
                }

                pxr::VtMatrix4dArray skinXforms;
                if (skelQuery.ComputeSkinningTransforms(&skinXforms, tc)) {
                    info.skinningTransforms.reserve(skinXforms.size());
                    for (const pxr::GfMatrix4d& sm : skinXforms) {
                        info.skinningTransforms.push_back(gfMatrixToGlm(sm));
                    }
                }

                m_skeletons.push_back(std::move(info));

                // Populate pure-STL SkeletonInspectorData (with parent indices via UsdSkelTopology)
                const SkelInfo& storedInfo = m_skeletons.back();
                SkeletonInspectorData insp;
                insp.skeletonPath = storedInfo.skeletonPath;
                insp.name = storedInfo.name;
                insp.jointNames = storedInfo.jointNames;
                insp.jointCount = static_cast<uint32_t>(storedInfo.jointNames.size());
                insp.animatedWorldTransforms = storedInfo.jointWorldTransforms;
                const pxr::UsdSkelTopology& topo = skelQuery.GetTopology();
                insp.jointParents.resize(insp.jointCount, -1);
                for (uint32_t j = 0; j < insp.jointCount; ++j) {
                    insp.jointParents[j] = (j < topo.size()) ? static_cast<int32_t>(topo.GetParent(j)) : -1;
                }
                m_skeletonInspectors.push_back(std::move(insp));

                skeletonPathToIndex.emplace(skelPath, skelIdx);
                m_impl->skeletonBindings.push_back(Impl::SkeletonBinding{skelIdx, skel.GetPrim().GetPath(), skelQuery});
            } else {
                skelIdx = skelIt->second;
            }

            for (const pxr::UsdSkelSkinningQuery& sq : binding.GetSkinningTargets()) {
                if (sq.IsValid() && sq.GetPrim().IsValid()) {
                    skinnedMeshLookup.emplace(sq.GetPrim().GetPath().GetString(), std::make_pair(skelIdx, sq));
                }
            }
        }
    }

    // Main stage traversal (default predicate automatically skips class/abstract & inactive prims)
    pxr::UsdPrimRange range = rawStage->Traverse();
    for (auto it = range.begin(); it != range.end(); ++it) {
        const pxr::UsdPrim& prim = *it;

        if (!isPrimVisibleAndRenderable(prim, tc, m_loadOptions.purposeMode)) {
            it.PruneChildren();
            continue;
        }

        // 1. Native USD Scenegraph Instancing (instanceable = true)
        if (prim.IsInstance()) {
            pxr::UsdPrimRange proxyRange(prim, pxr::UsdTraverseInstanceProxies());
            for (auto pIt = proxyRange.begin(); pIt != proxyRange.end(); ++pIt) {
                const pxr::UsdPrim& proxyPrim = *pIt;
                if (proxyPrim == prim) {
                    continue;
                }
                if (!isPrimVisibleAndRenderable(proxyPrim, tc, m_loadOptions.purposeMode)) {
                    pIt.PruneChildren();
                    continue;
                }

                if (proxyPrim.IsA<pxr::UsdGeomMesh>()) {
                    if (isHiddenByRendererVisibilityPrimvars(proxyPrim, tc)) {
                        continue;
                    }
                    const pxr::UsdPrim protoMeshPrim = proxyPrim.GetPrimInPrototype();
                    const pxr::UsdGeomMesh protoUsdMesh(protoMeshPrim.IsValid() ? protoMeshPrim : proxyPrim);
                    const std::string proxyPathStr = proxyPrim.GetPath().GetString();
                    const auto skelMatch = skinnedMeshLookup.find(proxyPathStr);
                    const bool isSkinned = (skelMatch != skinnedMeshLookup.end()) &&
                                           (skelMatch->second.first < m_impl->skeletonBindings.size());

                    int32_t protoId = -1;
                    if (isSkinned) {
                        // Dedicated prototype per skinned instance so deformation never mutates shared static geometry
                        const std::string preferredUv = resolvePreferredUvPrimvar(proxyPrim);
                        Mesh skinnedProto;
                        auto matResolver = [&](const pxr::UsdPrim& p) { return resolveOrAddMaterial(p); };
                        if (!MeshExtractor::extract(protoUsdMesh, skinnedProto, tc, matResolver, proxyPrim,
                                                    preferredUv)) {
                            continue;
                        }
                        protoId = static_cast<int32_t>(m_prototypes.size());
                        skinnedProto.setPrototypeId(protoId);
                        skinnedProto.setPrototypePath(proxyPathStr);
                        m_prototypes.push_back(std::move(skinnedProto));
                    } else {
                        protoId = getOrExtractPrototype(protoUsdMesh, proxyPrim);
                        if (protoId < 0) {
                            continue;
                        }
                    }

                    int32_t matIdx = -1;
                    std::string matPath;
                    std::vector<SubMesh> subMeshes;
                    resolveInstanceMaterials(proxyPrim, m_prototypes[static_cast<size_t>(protoId)], matIdx, matPath,
                                             subMeshes);

                    const pxr::UsdPrim xformPrim =
                        isSkinned ? m_impl->skeletonBindings[skelMatch->second.first].skelQuery.GetPrim() : proxyPrim;
                    const glm::mat4 worldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(xformPrim));

                    const uint32_t meshIdx = emitMeshInstance(
                        protoId, worldXf, proxyPathStr, proxyPrim.GetName().GetString(), matIdx, matPath, subMeshes,
                        true,  // isInstance
                        false, // isPointInstance
                        -1, isSkinned);

                    m_impl->animatedMeshes.push_back(Impl::AnimatedMeshBinding{meshIdx, xformPrim.GetPath()});
                    primPathToMeshIndices[proxyPathStr].push_back(meshIdx);

                    if (isSkinned) {
                        registerSkinnedMesh(meshIdx, protoId, protoUsdMesh, proxyPrim, skelMatch->second.first,
                                            skelMatch->second.second);
                    }
                } else if (proxyPrim.IsA<pxr::UsdGeomBasisCurves>()) {
                    if (isHiddenByRendererVisibilityPrimvars(proxyPrim, tc)) {
                        continue;
                    }
                    const pxr::UsdPrim protoCurvesPrim = proxyPrim.GetPrimInPrototype();
                    const pxr::UsdGeomBasisCurves protoCurves(protoCurvesPrim.IsValid() ? protoCurvesPrim : proxyPrim);
                    const glm::mat4 worldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(proxyPrim));
                    const int32_t protoId =
                        getOrExtractCurvesPrototype(protoCurves, proxyPrim, computeMatrixMaxLinearScale(worldXf));
                    if (protoId < 0) {
                        continue;
                    }

                    int32_t matIdx = -1;
                    std::string matPath;
                    std::vector<SubMesh> subMeshes;
                    resolveInstanceMaterials(proxyPrim, m_prototypes[static_cast<size_t>(protoId)], matIdx, matPath,
                                             subMeshes);

                    const uint32_t meshIdx = emitMeshInstance(protoId, worldXf, proxyPrim.GetPath().GetString(),
                                                              proxyPrim.GetName().GetString(), matIdx, matPath,
                                                              subMeshes, true, false, -1, false);
                    m_impl->animatedMeshes.push_back(Impl::AnimatedMeshBinding{meshIdx, proxyPrim.GetPath()});
                    primPathToMeshIndices[proxyPrim.GetPath().GetString()].push_back(meshIdx);
                } else if (proxyPrim.IsA<pxr::UsdGeomPoints>()) {
                    if (isHiddenByRendererVisibilityPrimvars(proxyPrim, tc)) {
                        continue;
                    }
                    const pxr::UsdPrim protoPtsPrim = proxyPrim.GetPrimInPrototype();
                    const pxr::UsdGeomPoints protoPts(protoPtsPrim.IsValid() ? protoPtsPrim : proxyPrim);
                    const int32_t protoId = getOrExtractPointsPrototype(protoPts, proxyPrim);
                    if (protoId < 0) {
                        continue;
                    }

                    int32_t matIdx = -1;
                    std::string matPath;
                    std::vector<SubMesh> subMeshes;
                    resolveInstanceMaterials(proxyPrim, m_prototypes[static_cast<size_t>(protoId)], matIdx, matPath,
                                             subMeshes);

                    const glm::mat4 worldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(proxyPrim));
                    const uint32_t meshIdx = emitMeshInstance(protoId, worldXf, proxyPrim.GetPath().GetString(),
                                                              proxyPrim.GetName().GetString(), matIdx, matPath,
                                                              subMeshes, true, false, -1, false);
                    m_impl->animatedMeshes.push_back(Impl::AnimatedMeshBinding{meshIdx, proxyPrim.GetPath()});
                    primPathToMeshIndices[proxyPrim.GetPath().GetString()].push_back(meshIdx);
                } else if (proxyPrim.IsA<pxr::UsdVolVolume>()) {
                    extractVolumePrim(proxyPrim);
                } else if (isUsdLuxLightPrim(proxyPrim)) {
                    extractLightPrim(proxyPrim);
                } else if (proxyPrim.IsA<pxr::UsdGeomCamera>()) {
                    extractCameraPrim(proxyPrim);
                }
            }

            it.PruneChildren();
            continue;
        }

        // 2. UsdGeomPointInstancer (ComputeInstanceTransformsAtTime + ComputeMaskAtTime)
        if (prim.IsA<pxr::UsdGeomPointInstancer>()) {
            const pxr::UsdGeomPointInstancer instancer(prim);
            pxr::SdfPathVector protoTargets;
            instancer.GetPrototypesRel().GetTargets(&protoTargets);

            pxr::VtIntArray protoIndices;
            instancer.GetProtoIndicesAttr().Get(&protoIndices, tc);

            pxr::VtMatrix4dArray instanceXforms;
            const bool xformsOk = instancer.ComputeInstanceTransformsAtTime(
                &instanceXforms, tc, tc, pxr::UsdGeomPointInstancer::IncludeProtoXform,
                pxr::UsdGeomPointInstancer::IgnoreMask);

            // ComputeMaskAtTime accurately honors invisibleIds (empty mask means all visible)
            const std::vector<bool> mask = instancer.ComputeMaskAtTime(tc);

            if (xformsOk && !protoTargets.empty() && !protoIndices.empty()) {
                Impl::PointInstancerBinding piBinding;
                piBinding.instancerPath = prim.GetPath();
                piBinding.protoGroups.resize(protoTargets.size());
                piBinding.maskOrProtoTimeVarying = instancer.GetInvisibleIdsAttr().ValueMightBeTimeVarying() ||
                                                   instancer.GetIdsAttr().ValueMightBeTimeVarying() ||
                                                   instancer.GetProtoIndicesAttr().ValueMightBeTimeVarying();
                piBinding.initialRawInstanceCount = std::min(protoIndices.size(), instanceXforms.size());

                const glm::mat4 instancerWorldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));
                const size_t rawInstCount = std::min(protoIndices.size(), instanceXforms.size());
                std::vector<float> maxInstScaleByProto(protoTargets.size(), 0.0f);
                for (size_t instIdx = 0; instIdx < rawInstCount; ++instIdx) {
                    if (!mask.empty() && instIdx < mask.size() && !mask[instIdx]) {
                        continue;
                    }
                    const int pGroupIdx = protoIndices[instIdx];
                    if (pGroupIdx >= 0 && static_cast<size_t>(pGroupIdx) < maxInstScaleByProto.size()) {
                        const float s = computeMatrixMaxLinearScale(gfMatrixToGlm(instanceXforms[instIdx]));
                        maxInstScaleByProto[static_cast<size_t>(pGroupIdx)] =
                            std::max(maxInstScaleByProto[static_cast<size_t>(pGroupIdx)], s);
                    }
                }

                for (size_t pIdx = 0; pIdx < protoTargets.size(); ++pIdx) {
                    const pxr::UsdPrim protoRoot = rawStage->GetPrimAtPath(protoTargets[pIdx]);
                    if (!protoRoot.IsValid()) {
                        continue;
                    }

                    pxr::UsdPrimRange protoRange(protoRoot, pxr::UsdTraverseInstanceProxies());
                    for (auto prIt = protoRange.begin(); prIt != protoRange.end(); ++prIt) {
                        const pxr::UsdPrim& pmPrim = *prIt;
                        if (!isProtoSubtreePrimRenderable(pmPrim, protoRoot, tc, m_loadOptions.purposeMode)) {
                            prIt.PruneChildren();
                            continue;
                        }
                        const bool isMesh = pmPrim.IsA<pxr::UsdGeomMesh>();
                        const bool isCurves = pmPrim.IsA<pxr::UsdGeomBasisCurves>();
                        const bool isPoints = pmPrim.IsA<pxr::UsdGeomPoints>();
                        if (!isMesh && !isCurves && !isPoints) {
                            continue;
                        }
                        if (isHiddenByRendererVisibilityPrimvars(pmPrim, tc, protoRoot, prim)) {
                            continue;
                        }

                        glm::mat4 relToRoot(1.0f);
                        bool resetsStack = false;
                        if (pmPrim != protoRoot) {
                            relToRoot =
                                gfMatrixToGlm(xformCache.ComputeRelativeTransform(pmPrim, protoRoot, &resetsStack));
                        }

                        const pxr::UsdPrim geomSource =
                            pmPrim.IsInstanceProxy() && pmPrim.GetPrimInPrototype().IsValid()
                                ? pmPrim.GetPrimInPrototype()
                                : pmPrim;

                        int32_t protoId = -1;
                        if (isMesh) {
                            protoId = getOrExtractPrototype(pxr::UsdGeomMesh(geomSource), pmPrim, protoRoot);
                        } else if (isCurves) {
                            const float instScale =
                                (maxInstScaleByProto[pIdx] > 0.0f) ? maxInstScaleByProto[pIdx] : 1.0f;
                            const float worldScale =
                                resetsStack ? computeMatrixMaxLinearScale(stageRoot * relToRoot)
                                            : (computeMatrixMaxLinearScale(instancerWorldXf * relToRoot) * instScale);
                            protoId = getOrExtractCurvesPrototype(pxr::UsdGeomBasisCurves(geomSource), pmPrim,
                                                                  worldScale, protoRoot);
                        } else if (isPoints) {
                            protoId = getOrExtractPointsPrototype(pxr::UsdGeomPoints(geomSource), pmPrim, protoRoot);
                        }
                        if (protoId < 0) {
                            continue;
                        }

                        int32_t matIdx = -1;
                        std::string matPath;
                        std::vector<SubMesh> subMeshes;
                        resolveInstanceMaterials(pmPrim, m_prototypes[static_cast<size_t>(protoId)], matIdx, matPath,
                                                 subMeshes, protoRoot);

                        Impl::PointInstancerProtoMesh entry;
                        entry.prototypeId = protoId;
                        entry.protoRootPath = protoRoot.GetPath();
                        entry.protoMeshPath = pmPrim.GetPath();
                        entry.relToProtoRoot = relToRoot;
                        entry.resetsStack = resetsStack;
                        entry.materialIndex = matIdx;
                        entry.materialPath = std::move(matPath);
                        entry.subMeshes = std::move(subMeshes);
                        piBinding.protoGroups[pIdx].push_back(std::move(entry));
                    }
                }

                const std::string instancerPathStr = prim.GetPath().GetString();

                const size_t instanceCount = std::min(protoIndices.size(), instanceXforms.size());
                for (size_t instIdx = 0; instIdx < instanceCount; ++instIdx) {
                    if (!mask.empty() && instIdx < mask.size() && !mask[instIdx]) {
                        continue; // Hidden by invisibleIds
                    }

                    const int pGroupIdx = protoIndices[instIdx];
                    if (pGroupIdx < 0 || static_cast<size_t>(pGroupIdx) >= piBinding.protoGroups.size()) {
                        continue;
                    }

                    const glm::mat4 instLocalXf = gfMatrixToGlm(instanceXforms[instIdx]);
                    const auto& groupEntries = piBinding.protoGroups[static_cast<size_t>(pGroupIdx)];

                    for (size_t eIdx = 0; eIdx < groupEntries.size(); ++eIdx) {
                        const auto& entry = groupEntries[eIdx];
                        const glm::mat4 worldXf = entry.resetsStack
                                                      ? (stageRoot * entry.relToProtoRoot)
                                                      : (instancerWorldXf * instLocalXf * entry.relToProtoRoot);
                        const std::string instMeshPath =
                            instancerPathStr + "[" + std::to_string(instIdx) + "]/" + entry.protoMeshPath.GetName();
                        const std::string instMeshName = entry.protoMeshPath.GetName() + "_" + std::to_string(instIdx);

                        const uint32_t meshIdx =
                            emitMeshInstance(entry.prototypeId, worldXf, instMeshPath, instMeshName,
                                             entry.materialIndex, entry.materialPath, entry.subMeshes,
                                             true, // isInstance
                                             true, // isPointInstance
                                             static_cast<int32_t>(instIdx), false);

                        piBinding.slots.push_back(
                            Impl::PointInstancerInstanceSlot{meshIdx, instIdx, static_cast<size_t>(pGroupIdx), eIdx});
                        primPathToMeshIndices[instancerPathStr].push_back(meshIdx);
                    }
                }

                m_impl->pointInstancers.push_back(std::move(piBinding));
            }

            // Prune children so Prototypes/* are NOT also emitted as standalone world meshes
            it.PruneChildren();
            continue;
        }

        // 3. Regular UsdGeomMesh
        if (prim.IsA<pxr::UsdGeomMesh>()) {
            if (isHiddenByRendererVisibilityPrimvars(prim, tc)) {
                continue;
            }
            const pxr::UsdGeomMesh usdMesh(prim);
            const int32_t protoId = getOrExtractPrototype(usdMesh, prim);
            if (protoId < 0) {
                continue;
            }

            const std::string primPathStr = prim.GetPath().GetString();
            const auto skelMatch = skinnedMeshLookup.find(primPathStr);
            const bool isSkinned =
                (skelMatch != skinnedMeshLookup.end()) && (skelMatch->second.first < m_impl->skeletonBindings.size());

            // Per OpenUSD UsdSkel specification, ComputeSkinnedPoints/Normals emit vertices
            // in the bound Skeleton prim's local coordinate space.
            const pxr::UsdPrim xformPrim =
                isSkinned ? m_impl->skeletonBindings[skelMatch->second.first].skelQuery.GetPrim() : prim;

            const Mesh& proto = m_prototypes[static_cast<size_t>(protoId)];
            const glm::mat4 worldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(xformPrim));

            const uint32_t meshIdx =
                emitMeshInstance(protoId, worldXf, primPathStr, prim.GetName().GetString(), proto.getMaterialIndex(),
                                 proto.getMaterialPath(), proto.getSubMeshes(), false, false, -1, isSkinned);

            m_impl->animatedMeshes.push_back(Impl::AnimatedMeshBinding{meshIdx, xformPrim.GetPath()});
            primPathToMeshIndices[primPathStr].push_back(meshIdx);

            if (isSkinned) {
                registerSkinnedMesh(meshIdx, protoId, usdMesh, prim, skelMatch->second.first, skelMatch->second.second);
            }
            continue;
        }

        // 3b. UsdGeomBasisCurves (hair/fur/grass tubular/ribbon tessellation)
        if (prim.IsA<pxr::UsdGeomBasisCurves>()) {
            if (isHiddenByRendererVisibilityPrimvars(prim, tc)) {
                continue;
            }
            const pxr::UsdGeomBasisCurves usdCurves(prim);
            const glm::mat4 worldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));
            const int32_t protoId = getOrExtractCurvesPrototype(usdCurves, prim, computeMatrixMaxLinearScale(worldXf));
            if (protoId < 0) {
                continue;
            }

            const std::string primPathStr = prim.GetPath().GetString();
            const Mesh& proto = m_prototypes[static_cast<size_t>(protoId)];

            const uint32_t meshIdx =
                emitMeshInstance(protoId, worldXf, primPathStr, prim.GetName().GetString(), proto.getMaterialIndex(),
                                 proto.getMaterialPath(), proto.getSubMeshes(), false, false, -1, false);
            m_impl->animatedMeshes.push_back(Impl::AnimatedMeshBinding{meshIdx, prim.GetPath()});
            primPathToMeshIndices[primPathStr].push_back(meshIdx);
            continue;
        }

        // 3c. UsdGeomPoints (point cloud icosahedron splat tessellation)
        if (prim.IsA<pxr::UsdGeomPoints>()) {
            if (isHiddenByRendererVisibilityPrimvars(prim, tc)) {
                continue;
            }
            const pxr::UsdGeomPoints usdPoints(prim);
            const int32_t protoId = getOrExtractPointsPrototype(usdPoints, prim);
            if (protoId < 0) {
                continue;
            }

            const std::string primPathStr = prim.GetPath().GetString();
            const Mesh& proto = m_prototypes[static_cast<size_t>(protoId)];
            const glm::mat4 worldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));

            const uint32_t meshIdx =
                emitMeshInstance(protoId, worldXf, primPathStr, prim.GetName().GetString(), proto.getMaterialIndex(),
                                 proto.getMaterialPath(), proto.getSubMeshes(), false, false, -1, false);
            m_impl->animatedMeshes.push_back(Impl::AnimatedMeshBinding{meshIdx, prim.GetPath()});
            primPathToMeshIndices[primPathStr].push_back(meshIdx);
            continue;
        }

        // 3d. UsdVolVolume (3D volumetric cloud/fog/plume)
        if (prim.IsA<pxr::UsdVolVolume>()) {
            extractVolumePrim(prim);
            continue;
        }

        // 4. UsdLux Lights
        if (isUsdLuxLightPrim(prim)) {
            extractLightPrim(prim);
            continue;
        }

        // 5. UsdGeomCamera
        if (prim.IsA<pxr::UsdGeomCamera>()) {
            extractCameraPrim(prim);
            continue;
        }
    }

    // Resolve UsdLux shadow-linking (`collection:shadowLink:excludes` / `includes`) into up to 8 bitmask groups
    if (!m_lights.empty() && !m_instances.empty()) {
        struct ActiveShadowLink {
            uint32_t lightIndex = 0;
            pxr::UsdCollectionMembershipQuery query;
            bool useDirectExcludesFallback = false;
            pxr::SdfPathVector fallbackExcludes;
        };
        std::vector<ActiveShadowLink> activeShadowLinks;
        activeShadowLinks.reserve(m_impl->lightBindings.size());

        for (const auto& lb : m_impl->lightBindings) {
            if (lb.lightIndex >= m_lights.size()) {
                continue;
            }
            const pxr::UsdPrim lightPrim = rawStage->GetPrimAtPath(lb.primPath);
            if (!lightPrim.IsValid()) {
                continue;
            }
            const pxr::UsdLuxLightAPI lightApi(lightPrim);
            const pxr::UsdCollectionAPI shadowCol = lightApi.GetShadowLinkCollectionAPI();
            if (!shadowCol) {
                continue;
            }

            const bool hasExcludes = shadowCol.GetExcludesRel().HasAuthoredTargets();
            const bool hasIncludes = shadowCol.GetIncludesRel().HasAuthoredTargets();
            const bool hasIncRoot = shadowCol.GetIncludeRootAttr().HasAuthoredValue();
            const bool hasExpr = shadowCol.GetMembershipExpressionAttr().HasAuthoredValue();
            if (!hasExcludes && !hasIncludes && !hasIncRoot && !hasExpr) {
                continue;
            }

            ActiveShadowLink asl;
            asl.lightIndex = lb.lightIndex;
            asl.query = shadowCol.ComputeMembershipQuery();
            // If only excludes are authored and schema fallback includeRoot wasn't active on the prim,
            // fall back to direct prefix exclusion so every non-excluded prim still casts shadows.
            if (hasExcludes && !hasIncludes && !hasIncRoot && !hasExpr &&
                !asl.query.IsPathIncluded(pxr::SdfPath::AbsoluteRootPath())) {
                asl.useDirectExcludesFallback = true;
                shadowCol.GetExcludesRel().GetTargets(&asl.fallbackExcludes);
            }
            activeShadowLinks.push_back(std::move(asl));
        }

        if (!activeShadowLinks.empty()) {
            std::map<std::vector<uint32_t>, std::vector<uint32_t>> sigToInstances;
            std::vector<uint32_t> excludingLights;
            excludingLights.reserve(activeShadowLinks.size());

            for (uint32_t i = 0; i < static_cast<uint32_t>(m_instances.size()); ++i) {
                std::string pathStr = m_instances[i].primPath;
                if (m_instances[i].isPointInstance) {
                    const size_t bracketPos = pathStr.find('[');
                    if (bracketPos != std::string::npos) {
                        pathStr.resize(bracketPos);
                    }
                }
                if (pathStr.empty() || !pxr::SdfPath::IsValidPathString(pathStr)) {
                    continue;
                }
                const pxr::SdfPath instPath(pathStr);
                excludingLights.clear();

                for (const auto& asl : activeShadowLinks) {
                    bool excluded = false;
                    if (asl.useDirectExcludesFallback) {
                        for (const pxr::SdfPath& exc : asl.fallbackExcludes) {
                            if (!exc.IsEmpty() && instPath.HasPrefix(exc)) {
                                excluded = true;
                                break;
                            }
                        }
                    } else {
                        excluded = !asl.query.IsPathIncluded(instPath);
                    }
                    if (excluded) {
                        excludingLights.push_back(asl.lightIndex);
                    }
                }

                if (!excludingLights.empty()) {
                    sigToInstances[excludingLights].push_back(i);
                }
            }

            if (!sigToInstances.empty()) {
                struct ShadowGroupEntry {
                    std::vector<uint32_t> lights;
                    std::vector<uint32_t> instances;
                };
                std::vector<ShadowGroupEntry> groups;
                groups.reserve(sigToInstances.size());
                for (auto& kv : sigToInstances) {
                    groups.push_back(ShadowGroupEntry{kv.first, std::move(kv.second)});
                }
                std::sort(groups.begin(), groups.end(), [](const ShadowGroupEntry& a, const ShadowGroupEntry& b) {
                    if (a.instances.size() != b.instances.size()) {
                        return a.instances.size() > b.instances.size();
                    }
                    return a.lights < b.lights;
                });

                if (groups.size() > kMaxShadowExcludeGroups) {
                    usd_vk::Logger::warn(
                        "Scene: UsdLux shadowLink has {} distinct exclusion groups; clamping to {} bitmask slots",
                        groups.size(), kMaxShadowExcludeGroups);
                }

                const uint32_t assignedCount =
                    static_cast<uint32_t>(std::min<size_t>(groups.size(), kMaxShadowExcludeGroups));
                size_t totalExcludedInstances = 0;
                for (uint32_t g = 0; g < assignedCount; ++g) {
                    const uint8_t bitMask = static_cast<uint8_t>(1u << g);
                    for (uint32_t instIdx : groups[g].instances) {
                        m_instances[instIdx].shadowExcludeGroupMask |= bitMask;
                        if (instIdx < m_meshes.size()) {
                            m_meshes[instIdx].shadowExcludeGroupMask |= bitMask;
                        }
                        ++totalExcludedInstances;
                    }
                    for (uint32_t lightIdx : groups[g].lights) {
                        if (lightIdx < m_lights.size()) {
                            m_lights[lightIdx].shadowExcludeMask |= static_cast<uint32_t>(bitMask);
                        }
                    }
                }
                m_shadowExcludeGroupCount = assignedCount;
                usd_vk::Logger::info("Scene: UsdLux shadowLink resolved {} exclusion group(s) across {} mesh "
                                     "instance(s) and {} light(s)",
                                     assignedCount, totalExcludedInstances, activeShadowLinks.size());
            }
        }
    }

    // Apply initial CPU skinning deformation when GPU skinning is disabled
    if (!m_gpuSkinningEnabled) {
        applyCpuSkinningAtTimeCode(timeCode);
    }

    if (curvePlan.totalSegments > 0) {
        usd_vk::Logger::info("Scene: BasisCurves summary — {} prims, {} curves, {} segments, mode={} (subdiv={}, "
                             "stride={}), emitted {} / {} verts",
                             curvePlan.curvePrimCount, curvePlan.totalCurves, curvePlan.totalSegments,
                             curvePlan.useRibbon ? "Ribbon" : "Tubular", curvePlan.subdivisionsPerSegment,
                             curvePlan.strandStride, curvePlan.emittedVertices, curvePlan.globalVertexBudget);
    }

    // Collect pure-STL USD VariantSets across stage
    for (const pxr::UsdPrim& prim : rawStage->Traverse()) {
        if (!prim.HasVariantSets()) {
            continue;
        }
        const std::string primPathStr = prim.GetPath().GetString();
        for (const std::string& setName : m_stage->getVariantSetNames(primPathStr)) {
            SceneVariantSetInfo vInfo;
            vInfo.primPath = primPathStr;
            vInfo.variantSetName = setName;
            vInfo.variants = m_stage->getVariantNames(primPathStr, setName);
            vInfo.currentSelection = m_stage->getVariantSelection(primPathStr, setName);
            if (!vInfo.variants.empty()) {
                m_variantSets.push_back(std::move(vInfo));
            }
        }
    }

    // Build pure-STL SceneHierarchyNode tree (with parent/child links, meshIndices, bounds & visibility)
    std::unordered_map<std::string, uint32_t> volumePathToIndex;
    for (uint32_t vi = 0; vi < static_cast<uint32_t>(m_volumes.size()); ++vi) {
        volumePathToIndex.emplace(m_volumes[vi].primPath, vi);
    }

    pxr::UsdPrimRange hierRange = rawStage->Traverse(pxr::UsdTraverseInstanceProxies());
    for (auto hIt = hierRange.begin(); hIt != hierRange.end(); ++hIt) {
        const pxr::UsdPrim& hPrim = *hIt;
        const std::string hPath = hPrim.GetPath().GetString();

        int32_t parentIdx = -1;
        const pxr::UsdPrim parentPrim = hPrim.GetParent();
        if (parentPrim.IsValid() && !parentPrim.IsPseudoRoot()) {
            const auto pIt = m_impl->hierarchyPathToIndex.find(parentPrim.GetPath().GetString());
            if (pIt != m_impl->hierarchyPathToIndex.end()) {
                parentIdx = pIt->second;
            }
        }

        const int32_t nodeIdx = static_cast<int32_t>(m_hierarchy.size());
        SceneHierarchyNode node;
        node.primPath = hPath;
        node.name = hPrim.GetName().GetString();
        node.typeName = hPrim.GetTypeName().GetString();
        node.parentIndex = parentIdx;

        bool localVis = true;
        if (hPrim.IsA<pxr::UsdGeomImageable>()) {
            const pxr::UsdGeomImageable img(hPrim);
            pxr::TfToken visTok = pxr::UsdGeomTokens->inherited;
            if (img.GetVisibilityAttr().Get(&visTok, tc) && visTok == pxr::UsdGeomTokens->invisible) {
                localVis = false;
            }
        }
        bool glimpseHidden = false;
        const auto ovIt = m_impl->primVisibilityOverrides.find(hPath);
        if (ovIt != m_impl->primVisibilityOverrides.end()) {
            localVis = ovIt->second;
        } else {
            glimpseHidden = isHiddenByRendererVisibilityPrimvars(hPrim, tc);
        }

        const auto meshIt = primPathToMeshIndices.find(hPath);
        if (meshIt != primPathToMeshIndices.end()) {
            node.meshIndices = meshIt->second;
            for (uint32_t mIdx : node.meshIndices) {
                if (mIdx < m_meshes.size()) {
                    if (m_meshes[mIdx].worldBounds.isValid()) {
                        node.worldBounds.expand(m_meshes[mIdx].worldBounds);
                    }
                    if (node.materialPath.empty() && !m_meshes[mIdx].materialPath.empty()) {
                        node.materialPath = m_meshes[mIdx].materialPath;
                    }
                }
            }
        }
        if (ovIt == m_impl->primVisibilityOverrides.end() && !glimpseHidden &&
            hPrim.IsA<pxr::UsdGeomPointInstancer>() && node.meshIndices.empty() &&
            isPrimHiddenByRendererVisibilityPrimvars(hPrim, tc)) {
            glimpseHidden = true;
        }
        node.visible = localVis && !glimpseHidden;

        const auto volIt = volumePathToIndex.find(hPath);
        if (volIt != volumePathToIndex.end()) {
            const SceneVolume& vol = m_volumes[volIt->second];
            if (vol.worldBounds.isValid()) {
                node.worldBounds.expand(vol.worldBounds);
            }
        }

        m_impl->hierarchyPathToIndex.emplace(hPath, nodeIdx);
        m_impl->hierarchyLocalVisible.push_back(localVis);
        m_impl->hierarchyGlimpseHidden.push_back(glimpseHidden);
        m_hierarchy.push_back(std::move(node));

        if (parentIdx >= 0 && static_cast<size_t>(parentIdx) < m_hierarchy.size()) {
            m_hierarchy[static_cast<size_t>(parentIdx)].childrenIndices.push_back(nodeIdx);
        }

        if (hPrim.IsA<pxr::UsdGeomPointInstancer>()) {
            hIt.PruneChildren();
        }
    }

    // Propagate world bounds bottom-up from children to parent nodes (DFS pre-order: parent < child)
    for (size_t i = m_hierarchy.size(); i > 0; --i) {
        const SceneHierarchyNode& child = m_hierarchy[i - 1];
        if (child.parentIndex >= 0 && static_cast<size_t>(child.parentIndex) < m_hierarchy.size() &&
            child.worldBounds.isValid()) {
            m_hierarchy[static_cast<size_t>(child.parentIndex)].worldBounds.expand(child.worldBounds);
        }
    }

    // Bind stable non-owning prototype pointers now that m_prototypes will no longer reallocate
    for (auto& md : m_meshes) {
        if (md.prototypeId >= 0 && static_cast<size_t>(md.prototypeId) < m_prototypes.size()) {
            md.prototype = &m_prototypes[static_cast<size_t>(md.prototypeId)];
        }
    }

    refreshHierarchyVisibility();
    recomputeSceneBounds();
    m_prototypeVertexRevisions.assign(m_prototypes.size(), m_dynamicVertexRevision);
    m_hasEvaluatedTimeCode = true;
    return true;
}

std::vector<uint32_t> Scene::getDirtyDynamicPrototypeIdsSince(uint64_t sinceDynamicVertexRevision) const {
    std::vector<uint32_t> result;
    for (uint32_t protoId : m_dynamicPrototypeIds) {
        if (protoId < m_prototypeVertexRevisions.size() &&
            m_prototypeVertexRevisions[protoId] > sinceDynamicVertexRevision) {
            result.push_back(protoId);
        }
    }
    return result;
}

void Scene::recomputeSceneBounds() {
    m_bounds = usd_vk::Bounds{};
    for (const auto& mesh : m_meshes) {
        if (mesh.visible && mesh.worldBounds.isValid()) {
            m_bounds.expand(mesh.worldBounds);
        }
    }
    for (const auto& vol : m_volumes) {
        if (vol.visible && vol.worldBounds.isValid()) {
            m_bounds.expand(vol.worldBounds);
        }
    }

    if (m_bounds.isValid()) {
        m_minBounds = m_bounds.getMin();
        m_maxBounds = m_bounds.getMax();
    } else {
        m_minBounds = glm::vec3(0.0f);
        m_maxBounds = glm::vec3(1.0f);
    }
}

void Scene::updateAnimation(double timeSeconds) {
    if (!m_loaded) {
        return;
    }
    const double fps = (m_fps > 0.0) ? m_fps : 24.0;
    updateAnimationAtTimeCode(timeSeconds * fps);
}

bool Scene::updateAnimationAtTimeCode(double timeCode) {
    if (!m_loaded || !m_stage || !m_stage->isValid()) {
        return false;
    }

    if (m_hasEvaluatedTimeCode && std::abs(timeCode - m_currentTimeCode) <= 1e-6) {
        return false;
    }

    pxr::UsdStageRefPtr rawStage = USDStageInternal::getRawStage(*m_stage);
    if (!rawStage) {
        return false;
    }

    m_currentTimeCode = timeCode;
    m_hasEvaluatedTimeCode = true;
    m_dirtyDynamicPrototypeIds.clear();

    const pxr::UsdTimeCode tc(timeCode);
    const glm::mat4& stageRoot = m_impl->stageRootTransform;

    pxr::UsdGeomXformCache xformCache(tc);

    bool anyTransformChanged = false;
    bool anyInstanceMovedThisStep = false;
    bool anyDynamicVertexChanged = false;
    bool anyGeometryChanged = false;
    bool anyLightChanged = false;

    auto preserveInstanceSubMeshMaterials = [](const std::vector<SubMesh>& oldSubs,
                                               const std::vector<SubMesh>& newProtoSubs, int32_t fallbackMatIdx,
                                               const std::string& fallbackMatPath) -> std::vector<SubMesh> {
        std::unordered_map<std::string, std::pair<int32_t, std::string>> oldMap;
        oldMap.reserve(oldSubs.size());
        for (const auto& osm : oldSubs) {
            if (osm.materialIndex >= 0) {
                oldMap.emplace(osm.name, std::make_pair(osm.materialIndex, osm.materialPath));
            }
        }
        std::vector<SubMesh> out = newProtoSubs;
        for (auto& sm : out) {
            auto found = oldMap.find(sm.name);
            if (found != oldMap.end()) {
                sm.materialIndex = found->second.first;
                sm.materialPath = found->second.second;
            } else if (fallbackMatIdx >= 0) {
                sm.materialIndex = fallbackMatIdx;
                sm.materialPath = fallbackMatPath;
            }
        }
        return out;
    };

    // 0. Re-evaluate time-sampled USD prim visibility (preserving explicit user overrides)
    {
        bool anyLocalVisChanged = false;
        for (size_t i = 0; i < m_hierarchy.size() && i < m_impl->hierarchyLocalVisible.size(); ++i) {
            const std::string& hPath = m_hierarchy[i].primPath;
            if (m_impl->primVisibilityOverrides.find(hPath) != m_impl->primVisibilityOverrides.end()) {
                continue;
            }
            if (!pxr::SdfPath::IsValidPathString(hPath)) {
                continue;
            }
            const pxr::UsdPrim hPrim = rawStage->GetPrimAtPath(pxr::SdfPath(hPath));
            if (!hPrim.IsValid() || !hPrim.IsA<pxr::UsdGeomImageable>()) {
                continue;
            }
            const pxr::UsdGeomImageable img(hPrim);
            pxr::TfToken visTok = pxr::UsdGeomTokens->inherited;
            const bool localVis =
                !(img.GetVisibilityAttr().Get(&visTok, tc) && visTok == pxr::UsdGeomTokens->invisible);
            if (m_impl->hierarchyLocalVisible[i] != localVis) {
                m_impl->hierarchyLocalVisible[i] = localVis;
                anyLocalVisChanged = true;
            }
            if (i < m_impl->hierarchyGlimpseHidden.size()) {
                const bool glimpseHidden =
                    isHiddenByRendererVisibilityPrimvars(hPrim, tc) ||
                    (hPrim.IsA<pxr::UsdGeomPointInstancer>() && m_hierarchy[i].meshIndices.empty() &&
                     isPrimHiddenByRendererVisibilityPrimvars(hPrim, tc));
                if (m_impl->hierarchyGlimpseHidden[i] != glimpseHidden) {
                    m_impl->hierarchyGlimpseHidden[i] = glimpseHidden;
                    anyLocalVisChanged = true;
                }
            }
        }
        if (anyLocalVisChanged) {
            bool anyLightVisChanged = false;
            bool anyNonLightVisChanged = false;
            if (refreshHierarchyVisibility(&anyLightVisChanged, &anyNonLightVisChanged)) {
                if (anyNonLightVisChanged) {
                    anyTransformChanged = true;
                }
                if (anyLightVisChanged) {
                    anyLightChanged = true;
                }
            }
        }
    }

    // 1. Update regular & scenegraph-instanced meshes
    for (const auto& binding : m_impl->animatedMeshes) {
        if (binding.meshIndex >= m_meshes.size()) {
            continue;
        }
        const pxr::UsdPrim prim = rawStage->GetPrimAtPath(binding.primPath);
        if (!prim.IsValid()) {
            continue;
        }

        const glm::mat4 newWorldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));
        MeshData& md = m_meshes[binding.meshIndex];
        SceneInstance& inst = m_instances[binding.meshIndex];
        const bool prevDiffersCurr = matricesDiffer(inst.prevTransform, inst.transform);
        inst.prevTransform = inst.transform;

        if (matricesDiffer(md.transform, newWorldXf)) {
            md.transform = newWorldXf;
            decomposeTransformMatrix(md.transform, md.translation, md.rotation, md.scale);
            md.worldBounds = transformBounds(md.localBounds, md.transform);
            inst.transform = md.transform;
            inst.worldBounds = md.worldBounds;
            anyTransformChanged = true;
            anyInstanceMovedThisStep = true;
        } else if (prevDiffersCurr) {
            // Object came to rest on this frame: bump transform revision so GPU prevTransform catches up
            anyTransformChanged = true;
        }
    }

    // 2. Update PointInstancers (transforms, animated prototype children, mask/protoIndices)
    for (auto& piBinding : m_impl->pointInstancers) {
        const pxr::UsdPrim instPrim = rawStage->GetPrimAtPath(piBinding.instancerPath);
        if (!instPrim.IsValid()) {
            continue;
        }
        const pxr::UsdGeomPointInstancer instancer(instPrim);
        pxr::VtMatrix4dArray instanceXforms;
        if (!instancer.ComputeInstanceTransformsAtTime(&instanceXforms, tc, tc,
                                                       pxr::UsdGeomPointInstancer::IncludeProtoXform,
                                                       pxr::UsdGeomPointInstancer::IgnoreMask)) {
            continue;
        }

        const std::vector<bool> mask = instancer.ComputeMaskAtTime(tc);
        pxr::VtIntArray protoIndices;
        instancer.GetProtoIndicesAttr().Get(&protoIndices, tc);

        // Check for structural PointInstancer changes (newly visible unemitted instance, proto switch, or growth)
        if (piBinding.maskOrProtoTimeVarying || instanceXforms.size() > piBinding.initialRawInstanceCount) {
            const size_t rawCount = std::min(protoIndices.size(), instanceXforms.size());
            std::vector<uint8_t> hasSlotForRaw(rawCount, 0u);
            bool needStructuralReextract = false;
            for (const auto& slot : piBinding.slots) {
                if (slot.rawInstanceIndex < rawCount) {
                    hasSlotForRaw[slot.rawInstanceIndex] = 1u;
                    const bool nowVisible =
                        mask.empty() || slot.rawInstanceIndex >= mask.size() || mask[slot.rawInstanceIndex];
                    if (nowVisible && protoIndices[slot.rawInstanceIndex] >= 0 &&
                        static_cast<size_t>(protoIndices[slot.rawInstanceIndex]) != slot.protoGroupIndex) {
                        needStructuralReextract = true;
                        break;
                    }
                }
            }
            if (!needStructuralReextract) {
                for (size_t r = 0; r < rawCount; ++r) {
                    const bool nowVisible = mask.empty() || r >= mask.size() || mask[r];
                    const int pGroup = protoIndices[r];
                    if (nowVisible && !hasSlotForRaw[r] && pGroup >= 0 &&
                        static_cast<size_t>(pGroup) < piBinding.protoGroups.size() &&
                        !piBinding.protoGroups[static_cast<size_t>(pGroup)].empty()) {
                        needStructuralReextract = true;
                        break;
                    }
                }
            }
            if (needStructuralReextract) {
                if (extractSceneAtTimeCode(timeCode)) {
                    ++m_geometryRevision;
                    ++m_lightRevision;
                    ++m_transformRevision;
                    ++m_revision;
                    return true;
                }
                return false;
            }
        }

        // Re-evaluate animated child transforms inside prototype subtrees
        for (auto& group : piBinding.protoGroups) {
            for (auto& entry : group) {
                const pxr::UsdPrim pmPrim = rawStage->GetPrimAtPath(entry.protoMeshPath);
                const pxr::UsdPrim protoRoot = rawStage->GetPrimAtPath(entry.protoRootPath);
                if (pmPrim.IsValid() && protoRoot.IsValid() && pmPrim != protoRoot) {
                    bool resetsStack = false;
                    entry.relToProtoRoot =
                        gfMatrixToGlm(xformCache.ComputeRelativeTransform(pmPrim, protoRoot, &resetsStack));
                    entry.resetsStack = resetsStack;
                }
            }
        }

        const glm::mat4 instancerWorldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(instPrim));

        // Respect parent hierarchy visibility on the PointInstancer node itself
        bool instancerNodeVisible = true;
        if (const auto hIt = m_impl->hierarchyPathToIndex.find(piBinding.instancerPath.GetString());
            hIt != m_impl->hierarchyPathToIndex.end() && static_cast<size_t>(hIt->second) < m_hierarchy.size()) {
            instancerNodeVisible = m_hierarchy[static_cast<size_t>(hIt->second)].visible;
        }

        for (const auto& slot : piBinding.slots) {
            if (slot.meshIndex >= m_meshes.size() || slot.protoGroupIndex >= piBinding.protoGroups.size()) {
                continue;
            }
            const auto& group = piBinding.protoGroups[slot.protoGroupIndex];
            if (slot.protoSubMeshEntryIndex >= group.size()) {
                continue;
            }

            MeshData& md = m_meshes[slot.meshIndex];
            SceneInstance& inst = m_instances[slot.meshIndex];

            const bool inBounds = (slot.rawInstanceIndex < instanceXforms.size()) &&
                                  (protoIndices.empty() || slot.rawInstanceIndex < protoIndices.size());
            const bool maskVisible =
                inBounds && (mask.empty() || slot.rawInstanceIndex >= mask.size() || mask[slot.rawInstanceIndex]);
            const bool slotVisible = instancerNodeVisible && maskVisible;
            if (md.visible != slotVisible || inst.visible != slotVisible) {
                md.visible = slotVisible;
                inst.visible = slotVisible;
                anyTransformChanged = true;
            }
            if (!inBounds) {
                inst.prevTransform = inst.transform;
                continue;
            }

            const auto& entry = group[slot.protoSubMeshEntryIndex];
            const glm::mat4 newWorldXf =
                entry.resetsStack
                    ? (stageRoot * entry.relToProtoRoot)
                    : (instancerWorldXf * gfMatrixToGlm(instanceXforms[slot.rawInstanceIndex]) * entry.relToProtoRoot);

            const bool prevDiffersCurr = matricesDiffer(inst.prevTransform, inst.transform);
            inst.prevTransform = inst.transform;

            if (matricesDiffer(md.transform, newWorldXf)) {
                md.transform = newWorldXf;
                decomposeTransformMatrix(md.transform, md.translation, md.rotation, md.scale);
                md.worldBounds = transformBounds(md.localBounds, md.transform);
                inst.transform = md.transform;
                inst.worldBounds = md.worldBounds;
                anyTransformChanged = true;
                anyInstanceMovedThisStep = true;
            } else if (prevDiffersCurr) {
                anyTransformChanged = true;
            }
        }
    }
    m_hasPendingTransformVelocity = anyInstanceMovedThisStep;

    // 3. Update UsdSkel skeletons and skinned meshes
    for (const auto& skelBinding : m_impl->skeletonBindings) {
        if (skelBinding.skeletonIndex >= m_skeletons.size()) {
            continue;
        }
        SkelInfo& info = m_skeletons[skelBinding.skeletonIndex];

        pxr::VtMatrix4dArray jointWorldXforms;
        if (skelBinding.skelQuery.ComputeJointWorldTransforms(&jointWorldXforms, &xformCache)) {
            info.jointWorldTransforms.resize(jointWorldXforms.size());
            for (size_t j = 0; j < jointWorldXforms.size(); ++j) {
                const glm::mat4 newM = stageRoot * gfMatrixToGlm(jointWorldXforms[j]);
                if (matricesDiffer(info.jointWorldTransforms[j], newM)) {
                    info.jointWorldTransforms[j] = newM;
                    anyTransformChanged = true;
                }
            }
            if (skelBinding.skeletonIndex < m_skeletonInspectors.size()) {
                m_skeletonInspectors[skelBinding.skeletonIndex].animatedWorldTransforms = info.jointWorldTransforms;
            }
        }

        pxr::VtMatrix4dArray skinXforms;
        if (skelBinding.skelQuery.ComputeSkinningTransforms(&skinXforms, tc)) {
            info.skinningTransforms.resize(skinXforms.size());
            for (size_t j = 0; j < skinXforms.size(); ++j) {
                info.skinningTransforms[j] = gfMatrixToGlm(skinXforms[j]);
            }

            // Update GPU skinning matrix palettes & optionally deform CPU meshes bound to this skeleton
            for (const auto& smb : m_impl->skinnedMeshBindings) {
                if (smb.skeletonIndex != skelBinding.skeletonIndex || smb.meshIndex >= m_meshes.size() ||
                    smb.prototypeId < 0 || static_cast<size_t>(smb.prototypeId) >= m_prototypes.size()) {
                    continue;
                }

                if (smb.gpuSkinnedIndex < m_gpuSkinnedMeshes.size()) {
                    GpuSkinnedMeshData& gpuData = m_gpuSkinnedMeshes[smb.gpuSkinnedIndex];
                    gpuData.geomBindTransform = gfMatrixToGlm(smb.skinningQuery.GetGeomBindTransform(tc));
                    std::vector<glm::mat4> newPalette =
                        computeMeshSkinningMatrices(skinXforms, smb.skinningQuery, gpuData.geomBindTransform);
                    bool paletteChanged = (newPalette.size() != gpuData.skinningMatrices.size());
                    if (!paletteChanged) {
                        for (size_t j = 0; j < newPalette.size(); ++j) {
                            if (matricesDiffer(gpuData.skinningMatrices[j], newPalette[j])) {
                                paletteChanged = true;
                                break;
                            }
                        }
                    }
                    if (paletteChanged) {
                        gpuData.skinningMatrices = std::move(newPalette);
                        anyTransformChanged = true;
                    }
                }

                if (m_gpuSkinningEnabled) {
                    continue;
                }

                pxr::VtVec3fArray skinnedPts = smb.restPoints;
                if (smb.skinningQuery.ComputeSkinnedPoints(skinXforms, &skinnedPts, tc)) {
                    MeshData& md = m_meshes[smb.meshIndex];
                    Mesh& proto = m_prototypes[static_cast<size_t>(smb.prototypeId)];
                    const auto& ptMap = proto.getOriginalPointIndices();
                    bool vertsMoved = false;

                    for (size_t v = 0; v < md.vertices.size() && v < ptMap.size(); ++v) {
                        const uint32_t origIdx = ptMap[v];
                        if (origIdx < skinnedPts.size()) {
                            const pxr::GfVec3f& p = skinnedPts[origIdx];
                            const glm::vec3 newPos(p[0], p[1], p[2]);
                            if (glm::length(newPos - md.vertices[v]) > 1e-6f) {
                                md.vertices[v] = newPos;
                                vertsMoved = true;
                            }
                        }
                    }

                    if (vertsMoved) {
                        proto.getVerticesMutable() = md.vertices;
                        bool normalsUpdated = false;
                        if (smb.hasRestNormals) {
                            pxr::VtVec3fArray skinnedNormals = smb.restNormals;
                            if (smb.skinningQuery.ComputeSkinnedNormals(skinXforms, &skinnedNormals, tc)) {
                                for (size_t v = 0; v < md.normals.size() && v < ptMap.size(); ++v) {
                                    const uint32_t origIdx = ptMap[v];
                                    if (origIdx < skinnedNormals.size()) {
                                        const pxr::GfVec3f& n = skinnedNormals[origIdx];
                                        glm::vec3 nv(n[0], n[1], n[2]);
                                        const float len = glm::length(nv);
                                        md.normals[v] = (len > 1e-6f) ? (nv / len) : glm::vec3(0.0f, 1.0f, 0.0f);
                                    }
                                }
                                proto.setNormals(md.normals);
                                normalsUpdated = true;
                            }
                        }
                        if (!normalsUpdated) {
                            proto.computeNormals();
                            md.normals = proto.getNormals();
                        }
                        proto.computeTangents();
                        md.tangents = proto.getTangents();
                        proto.computeBounds();
                        md.localBounds = proto.getLocalBounds();
                        md.worldBounds = transformBounds(md.localBounds, md.transform);
                        m_instances[smb.meshIndex].worldBounds = md.worldBounds;
                        anyGeometryChanged = true;
                    }
                }
            }
        }
    }

    // 3b. Update time-sampled non-skinned UsdGeomMesh caches (geocache / CharFxCaches) in parallel
    // Each TimeSampledMeshPrototype owns a unique prototypeId, so per-prototype updates are 100% disjoint.
    if (!m_impl->timeSampledMeshes.empty()) {
        const size_t tsCount = m_impl->timeSampledMeshes.size();
        enum class TsUpdateStatus : uint8_t { Unchanged = 0, DynamicVerts = 1, Structural = 2 };
        std::vector<TsUpdateStatus> statuses(tsCount, TsUpdateStatus::Unchanged);

        auto processMeshAt = [&](size_t idx) {
            const auto& ts = m_impl->timeSampledMeshes[idx];
            if (ts.prototypeId < 0 || static_cast<size_t>(ts.prototypeId) >= m_prototypes.size()) {
                return;
            }
            const pxr::UsdPrim geomPrim = rawStage->GetPrimAtPath(ts.geomPrimPath);
            if (!geomPrim.IsValid() || !geomPrim.IsA<pxr::UsdGeomMesh>()) {
                return;
            }
            const pxr::UsdGeomMesh usdMesh(geomPrim);
            Mesh& proto = m_prototypes[static_cast<size_t>(ts.prototypeId)];

            if (!ts.topologyTimeVarying && (!ts.normalsTimeVarying || ts.normalsVertexAligned)) {
                pxr::VtVec3fArray newPts;
                if (!usdMesh.GetPointsAttr().Get(&newPts, tc) || newPts.empty()) {
                    return;
                }
                auto& protoVerts = proto.getVerticesMutable();
                const auto& ptMap = proto.getOriginalPointIndices();
                bool moved = false;
                for (size_t v = 0; v < protoVerts.size() && v < ptMap.size(); ++v) {
                    const uint32_t origIdx = ptMap[v];
                    if (origIdx < newPts.size()) {
                        const pxr::GfVec3f& p = newPts[origIdx];
                        const glm::vec3 newPos(p[0], p[1], p[2]);
                        if (glm::length(newPos - protoVerts[v]) > 1e-6f) {
                            protoVerts[v] = newPos;
                            moved = true;
                        }
                    }
                }

                bool normalsUpdated = false;
                bool normalsChanged = false;
                if (ts.normalsTimeVarying && ts.normalsVertexAligned) {
                    pxr::VtVec3fArray newNormals;
                    bool readOk = false;
                    if (ts.normalsFromPrimvar) {
                        const pxr::UsdGeomPrimvarsAPI pvApi(usdMesh);
                        const pxr::UsdGeomPrimvar npv = pvApi.GetPrimvar(pxr::TfToken("normals"));
                        if (npv && npv.HasValue()) {
                            readOk = npv.ComputeFlattened(&newNormals, tc) && !newNormals.empty();
                        }
                    } else {
                        readOk = usdMesh.GetNormalsAttr().Get(&newNormals, tc) && !newNormals.empty();
                    }

                    if (readOk) {
                        auto& protoNormals = proto.getNormalsMutable();
                        if (protoNormals.size() != protoVerts.size()) {
                            protoNormals.resize(protoVerts.size(), glm::vec3(0.0f, 1.0f, 0.0f));
                        }
                        for (size_t v = 0; v < protoNormals.size() && v < ptMap.size(); ++v) {
                            const uint32_t origIdx = ptMap[v];
                            if (origIdx < newNormals.size()) {
                                const pxr::GfVec3f& n = newNormals[origIdx];
                                glm::vec3 nv(n[0], n[1], n[2]);
                                const float len = glm::length(nv);
                                nv = (len > 1e-6f) ? (nv / len) : glm::vec3(0.0f, 1.0f, 0.0f);
                                if (glm::length(nv - protoNormals[v]) > 1e-5f) {
                                    protoNormals[v] = nv;
                                    normalsChanged = true;
                                }
                            }
                        }
                        normalsUpdated = true;
                    }
                }

                if (moved || normalsChanged) {
                    if (!normalsUpdated && moved) {
                        proto.computeNormals();
                    }
                    proto.computeTangents();
                    proto.computeBounds();
                    statuses[idx] = TsUpdateStatus::DynamicVerts;
                }
            } else {
                const pxr::UsdPrim bindPrim = rawStage->GetPrimAtPath(ts.bindingPrimPath);
                Mesh updatedProto;
                if (!MeshExtractor::extract(usdMesh, updatedProto, tc, nullptr, bindPrim, ts.preferredUvPrimvar)) {
                    return;
                }

                std::unordered_map<std::string, std::pair<int32_t, std::string>> oldSubMeshMats;
                for (const auto& osm : proto.getSubMeshes()) {
                    oldSubMeshMats.emplace(osm.name, std::make_pair(osm.materialIndex, osm.materialPath));
                }
                for (auto& sm : updatedProto.getSubMeshesMutable()) {
                    auto found = oldSubMeshMats.find(sm.name);
                    if (found != oldSubMeshMats.end()) {
                        sm.materialIndex = found->second.first;
                        sm.materialPath = found->second.second;
                    } else {
                        sm.materialIndex = proto.getMaterialIndex();
                        sm.materialPath = proto.getMaterialPath();
                    }
                }
                updatedProto.setPrototypeId(proto.getPrototypeId());
                updatedProto.setPrototypePath(proto.getPrototypePath());
                updatedProto.setMaterialIndex(proto.getMaterialIndex());
                updatedProto.setMaterialPath(proto.getMaterialPath());
                updatedProto.setIsDynamicGeometry(proto.isDynamicGeometry());

                const bool topoChanged = (updatedProto.getVertexCount() != proto.getVertexCount()) ||
                                         (updatedProto.getIndexCount() != proto.getIndexCount());
                bool changed = topoChanged;
                if (!changed) {
                    const auto& oldV = proto.getVertices();
                    const auto& newV = updatedProto.getVertices();
                    const auto& oldN = proto.getNormals();
                    const auto& newN = updatedProto.getNormals();
                    for (size_t v = 0; v < newV.size(); ++v) {
                        if (glm::length(newV[v] - oldV[v]) > 1e-6f ||
                            (v < oldN.size() && v < newN.size() && glm::length(newN[v] - oldN[v]) > 1e-5f)) {
                            changed = true;
                            break;
                        }
                    }
                }
                if (changed) {
                    proto = std::move(updatedProto);
                    statuses[idx] = (topoChanged || !proto.isDynamicGeometry()) ? TsUpdateStatus::Structural
                                                                                : TsUpdateStatus::DynamicVerts;
                }
            }
        };

        if (tsCount >= 4u) {
            pxr::WorkParallelForN(
                tsCount,
                [&](size_t begin, size_t end) {
                    for (size_t i = begin; i < end; ++i) {
                        processMeshAt(i);
                    }
                },
                4u);
        } else {
            for (size_t i = 0; i < tsCount; ++i) {
                processMeshAt(i);
            }
        }

        // Sequentially mirror updated prototypes into MeshData / SceneInstance & dirty list
        for (size_t i = 0; i < tsCount; ++i) {
            if (statuses[i] == TsUpdateStatus::Unchanged) {
                continue;
            }
            const auto& ts = m_impl->timeSampledMeshes[i];
            const Mesh& proto = m_prototypes[static_cast<size_t>(ts.prototypeId)];
            const bool isStructural = (statuses[i] == TsUpdateStatus::Structural);
            for (uint32_t meshIdx : ts.meshIndices) {
                if (meshIdx >= m_meshes.size()) {
                    continue;
                }
                MeshData& md = m_meshes[meshIdx];
                if (!md.isInstance && !md.isPointInstance) {
                    md.vertices = proto.getVertices();
                    md.normals = proto.getNormals();
                    md.tangents = proto.getTangents();
                    if (isStructural) {
                        md.indices = proto.getIndices();
                        md.texCoords = proto.getUVs();
                        md.colors = proto.getColors();
                    }
                }
                if (isStructural) {
                    md.subMeshes = preserveInstanceSubMeshMaterials(md.subMeshes, proto.getSubMeshes(),
                                                                    md.materialIndex, md.materialPath);
                }
                md.localBounds = proto.getLocalBounds();
                md.worldBounds = transformBounds(md.localBounds, md.transform);
                if (meshIdx < m_instances.size()) {
                    m_instances[meshIdx].worldBounds = md.worldBounds;
                }
            }
            if (isStructural) {
                anyGeometryChanged = true;
            } else {
                m_dirtyDynamicPrototypeIds.push_back(static_cast<uint32_t>(ts.prototypeId));
                anyDynamicVertexChanged = true;
            }
        }
    }

    // 3c. Update time-sampled UsdGeomBasisCurves caches (baked_procedurals / animated hair & fur) in parallel
    if (!m_impl->timeSampledCurves.empty()) {
        const size_t curveCount = m_impl->timeSampledCurves.size();
        struct CurveUpdateResult {
            Mesh updatedProto;
            bool changed = false;
            bool topoChanged = false;
        };
        std::vector<CurveUpdateResult> results(curveCount);

        auto processCurveAt = [&](size_t idx) {
            const auto& tsc = m_impl->timeSampledCurves[idx];
            if (tsc.prototypeId < 0 || static_cast<size_t>(tsc.prototypeId) >= m_prototypes.size()) {
                return;
            }
            const pxr::UsdPrim geomPrim = rawStage->GetPrimAtPath(tsc.geomPrimPath);
            if (!geomPrim.IsValid() || !geomPrim.IsA<pxr::UsdGeomBasisCurves>()) {
                return;
            }
            const pxr::UsdGeomBasisCurves usdCurves(geomPrim);
            const pxr::UsdPrim bindPrim = rawStage->GetPrimAtPath(tsc.bindingPrimPath);
            const Mesh& proto = m_prototypes[static_cast<size_t>(tsc.prototypeId)];

            Mesh updatedProto;
            const std::vector<uint8_t>* lockedMask = tsc.hasLockedStrandMask ? &tsc.lockedStrandMask : nullptr;
            bool ok = false;
            if (tsc.useRibbon) {
                ok = MeshExtractor::extractBasisCurvesRibbon(
                    usdCurves, updatedProto, tc, nullptr, bindPrim, tsc.subdivisionsPerSegment, tsc.strandStride, false,
                    tsc.maxVertices, tsc.preferredUvPrimvar, tsc.localToWorldScale, lockedMask, nullptr);
            } else {
                ok = MeshExtractor::extractBasisCurves(
                    usdCurves, updatedProto, tc, nullptr, bindPrim, tsc.radialSegments, tsc.subdivisionsPerSegment,
                    tsc.preferredUvPrimvar, tsc.localToWorldScale, lockedMask, nullptr);
            }
            if (!ok) {
                return;
            }

            updatedProto.setPrototypeId(proto.getPrototypeId());
            updatedProto.setPrototypePath(proto.getPrototypePath());
            updatedProto.setMaterialIndex(proto.getMaterialIndex());
            updatedProto.setMaterialPath(proto.getMaterialPath());
            updatedProto.setIsDynamicGeometry(proto.isDynamicGeometry());
            updatedProto.setIsBasisCurves(true);
            for (auto& sm : updatedProto.getSubMeshesMutable()) {
                sm.materialIndex = proto.getMaterialIndex();
                sm.materialPath = proto.getMaterialPath();
            }

            const bool topoChanged = (updatedProto.getVertexCount() != proto.getVertexCount()) ||
                                     (updatedProto.getIndexCount() != proto.getIndexCount());
            bool changed = topoChanged;
            if (!changed) {
                const auto& oldV = proto.getVertices();
                const auto& newV = updatedProto.getVertices();
                for (size_t v = 0; v < newV.size(); ++v) {
                    if (glm::length(newV[v] - oldV[v]) > 1e-6f) {
                        changed = true;
                        break;
                    }
                }
                if (!changed) {
                    const auto& oldW = proto.getCurveHalfWidths();
                    const auto& newW = updatedProto.getCurveHalfWidths();
                    if (oldW.size() != newW.size()) {
                        changed = true;
                    } else {
                        for (size_t v = 0; v < newW.size(); ++v) {
                            if (std::abs(newW[v] - oldW[v]) > 1e-6f) {
                                changed = true;
                                break;
                            }
                        }
                    }
                }
            }
            if (changed) {
                results[idx].updatedProto = std::move(updatedProto);
                results[idx].changed = true;
                results[idx].topoChanged = topoChanged;
            }
        };

        if (curveCount > 1u) {
            pxr::WorkParallelForN(
                curveCount,
                [&](size_t begin, size_t end) {
                    for (size_t i = begin; i < end; ++i) {
                        processCurveAt(i);
                    }
                },
                1u);
        } else {
            processCurveAt(0);
        }

        for (size_t i = 0; i < curveCount; ++i) {
            if (!results[i].changed) {
                continue;
            }
            const auto& tsc = m_impl->timeSampledCurves[i];
            Mesh& proto = m_prototypes[static_cast<size_t>(tsc.prototypeId)];
            proto = std::move(results[i].updatedProto);
            for (uint32_t meshIdx : tsc.meshIndices) {
                if (meshIdx >= m_meshes.size()) {
                    continue;
                }
                MeshData& md = m_meshes[meshIdx];
                if (!md.isInstance && !md.isPointInstance) {
                    md.vertices = proto.getVertices();
                    md.indices = proto.getIndices();
                    md.normals = proto.getNormals();
                    md.tangents = proto.getTangents();
                    md.texCoords = proto.getUVs();
                    md.colors = proto.getColors();
                }
                md.subMeshes = preserveInstanceSubMeshMaterials(md.subMeshes, proto.getSubMeshes(), md.materialIndex,
                                                                md.materialPath);
                md.localBounds = proto.getLocalBounds();
                md.worldBounds = transformBounds(md.localBounds, md.transform);
                md.isBasisCurves = proto.isBasisCurves();
                if (meshIdx < m_instances.size()) {
                    m_instances[meshIdx].worldBounds = md.worldBounds;
                    m_instances[meshIdx].isBasisCurves = md.isBasisCurves;
                }
            }
            if (results[i].topoChanged || !proto.isDynamicGeometry()) {
                anyGeometryChanged = true;
            } else {
                m_dirtyDynamicPrototypeIds.push_back(static_cast<uint32_t>(tsc.prototypeId));
                anyDynamicVertexChanged = true;
            }
        }
    }

    // 3d. Update time-sampled UsdGeomPoints (animated point clouds)
    if (!m_impl->timeSampledPoints.empty()) {
        for (const auto& tsp : m_impl->timeSampledPoints) {
            if (tsp.prototypeId < 0 || static_cast<size_t>(tsp.prototypeId) >= m_prototypes.size()) {
                continue;
            }
            const pxr::UsdPrim geomPrim = rawStage->GetPrimAtPath(tsp.geomPrimPath);
            if (!geomPrim.IsValid() || !geomPrim.IsA<pxr::UsdGeomPoints>()) {
                continue;
            }
            const pxr::UsdGeomPoints usdPoints(geomPrim);
            const pxr::UsdPrim bindPrim = rawStage->GetPrimAtPath(tsp.bindingPrimPath);
            Mesh& proto = m_prototypes[static_cast<size_t>(tsp.prototypeId)];

            Mesh updatedProto;
            if (!MeshExtractor::extractPoints(usdPoints, updatedProto, tc, nullptr, bindPrim)) {
                continue;
            }
            updatedProto.setPrototypeId(proto.getPrototypeId());
            updatedProto.setPrototypePath(proto.getPrototypePath());
            updatedProto.setMaterialIndex(proto.getMaterialIndex());
            updatedProto.setMaterialPath(proto.getMaterialPath());
            updatedProto.setIsDynamicGeometry(proto.isDynamicGeometry());
            for (auto& sm : updatedProto.getSubMeshesMutable()) {
                sm.materialIndex = proto.getMaterialIndex();
                sm.materialPath = proto.getMaterialPath();
            }

            const bool topoChanged = (updatedProto.getVertexCount() != proto.getVertexCount()) ||
                                     (updatedProto.getIndexCount() != proto.getIndexCount());
            bool changed = topoChanged;
            if (!changed) {
                const auto& oldV = proto.getVertices();
                const auto& newV = updatedProto.getVertices();
                for (size_t v = 0; v < newV.size(); ++v) {
                    if (glm::length(newV[v] - oldV[v]) > 1e-6f) {
                        changed = true;
                        break;
                    }
                }
            }
            if (!changed) {
                continue;
            }

            proto = std::move(updatedProto);
            for (uint32_t meshIdx : tsp.meshIndices) {
                if (meshIdx >= m_meshes.size()) {
                    continue;
                }
                MeshData& md = m_meshes[meshIdx];
                if (!md.isInstance && !md.isPointInstance) {
                    md.vertices = proto.getVertices();
                    md.indices = proto.getIndices();
                    md.normals = proto.getNormals();
                    md.tangents = proto.getTangents();
                    md.texCoords = proto.getUVs();
                    md.colors = proto.getColors();
                }
                md.subMeshes = preserveInstanceSubMeshMaterials(md.subMeshes, proto.getSubMeshes(), md.materialIndex,
                                                                md.materialPath);
                md.localBounds = proto.getLocalBounds();
                md.worldBounds = transformBounds(md.localBounds, md.transform);
                if (meshIdx < m_instances.size()) {
                    m_instances[meshIdx].worldBounds = md.worldBounds;
                }
            }
            if (topoChanged || !proto.isDynamicGeometry()) {
                anyGeometryChanged = true;
            } else {
                m_dirtyDynamicPrototypeIds.push_back(static_cast<uint32_t>(tsp.prototypeId));
                anyDynamicVertexChanged = true;
            }
        }
    }

    // 4. Update animated lights (transforms AND time-sampled UsdLux parameters)
    for (auto& lb : m_impl->lightBindings) {
        if (lb.lightIndex >= m_lights.size()) {
            continue;
        }
        const pxr::UsdPrim prim = rawStage->GetPrimAtPath(lb.primPath);
        if (!prim.IsValid()) {
            continue;
        }
        const glm::mat4 newWorldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));
        SceneLight& light = m_lights[lb.lightIndex];

        SceneLight updated = light;
        float rawWidth = lb.rawWidth;
        float rawHeight = lb.rawHeight;
        float rawRadius = lb.rawRadius;
        populateLightAttributes(prim, tc, updated, rawWidth, rawHeight, rawRadius);
        applyLightWorldTransform(updated, newWorldXf, rawWidth, rawHeight, rawRadius, m_impl->metersPerUnit,
                                 m_impl->stageUpIsZ);
        updated.shadowExcludeMask = light.shadowExcludeMask;
        if (const auto hIt = m_impl->hierarchyPathToIndex.find(light.primPath);
            hIt != m_impl->hierarchyPathToIndex.end() && static_cast<size_t>(hIt->second) < m_hierarchy.size()) {
            updated.visible = m_hierarchy[static_cast<size_t>(hIt->second)].visible;
        } else if (prim.IsA<pxr::UsdGeomImageable>()) {
            updated.visible = (pxr::UsdGeomImageable(prim).ComputeVisibility(tc) != pxr::UsdGeomTokens->invisible);
        }

        const bool lightChanged =
            matricesDiffer(light.transform, updated.transform) || glm::length(light.color - updated.color) > 1e-5f ||
            std::abs(light.intensity - updated.intensity) > 1e-5f ||
            std::abs(light.exposure - updated.exposure) > 1e-5f || light.normalize != updated.normalize ||
            light.twoSided != updated.twoSided || light.isCylinder != updated.isCylinder ||
            light.type != updated.type || light.treatAsPoint != updated.treatAsPoint ||
            light.treatAsLine != updated.treatAsLine || light.visibleInPrimaryRay != updated.visibleInPrimaryRay ||
            light.visible != updated.visible || std::abs(light.diffuseScale - updated.diffuseScale) > 1e-5f ||
            std::abs(light.specularScale - updated.specularScale) > 1e-5f ||
            std::abs(light.width - updated.width) > 1e-5f || std::abs(light.height - updated.height) > 1e-5f ||
            std::abs(light.radius - updated.radius) > 1e-5f || std::abs(light.angle - updated.angle) > 1e-5f ||
            std::abs(light.shapingConeAngle - updated.shapingConeAngle) > 1e-5f ||
            std::abs(light.shapingConeSoftness - updated.shapingConeSoftness) > 1e-5f ||
            std::abs(light.shapingFocus - updated.shapingFocus) > 1e-5f || light.texturePath != updated.texturePath ||
            light.shapingIesFile != updated.shapingIesFile || light.domePoleAxis != updated.domePoleAxis ||
            light.domeTextureFormat != updated.domeTextureFormat;

        if (lightChanged) {
            cacheEmbeddedAssetIfNeeded(updated.texturePath, m_embeddedAssets);
            cacheEmbeddedAssetIfNeeded(updated.shapingIesFile, m_embeddedAssets);
            light = std::move(updated);
            lb.rawWidth = rawWidth;
            lb.rawHeight = rawHeight;
            lb.rawRadius = rawRadius;
            anyLightChanged = true;
        }
    }

    // 5. Update animated cameras (transforms AND time-sampled lens optics)
    for (const auto& cb : m_impl->cameraBindings) {
        if (cb.cameraIndex >= m_cameras.size()) {
            continue;
        }
        const pxr::UsdPrim prim = rawStage->GetPrimAtPath(cb.primPath);
        if (!prim.IsValid()) {
            continue;
        }
        const glm::mat4 newWorldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));
        SceneCamera& cam = m_cameras[cb.cameraIndex];
        if (matricesDiffer(cam.transform, newWorldXf)) {
            applyCameraWorldTransform(cam, newWorldXf);
            anyTransformChanged = true;
        }

        const pxr::UsdGeomCamera usdCam(prim);
        SceneCamera updatedOptics = cam;
        populateCameraOptics(usdCam, tc, newWorldXf, m_impl->metersPerUnit, updatedOptics);

        if (std::abs(cam.focalLength - updatedOptics.focalLength) > 1e-5f ||
            std::abs(cam.horizontalAperture - updatedOptics.horizontalAperture) > 1e-5f ||
            std::abs(cam.verticalAperture - updatedOptics.verticalAperture) > 1e-5f ||
            std::abs(cam.horizontalApertureOffset - updatedOptics.horizontalApertureOffset) > 1e-5f ||
            std::abs(cam.verticalApertureOffset - updatedOptics.verticalApertureOffset) > 1e-5f ||
            std::abs(cam.nearClip - updatedOptics.nearClip) > 1e-5f ||
            std::abs(cam.farClip - updatedOptics.farClip) > 1e-5f ||
            cam.isOrthographic != updatedOptics.isOrthographic ||
            std::abs(cam.orthoWidth - updatedOptics.orthoWidth) > 1e-5f ||
            std::abs(cam.orthoHeight - updatedOptics.orthoHeight) > 1e-5f) {
            cam.focalLength = updatedOptics.focalLength;
            cam.horizontalAperture = updatedOptics.horizontalAperture;
            cam.verticalAperture = updatedOptics.verticalAperture;
            cam.horizontalApertureOffset = updatedOptics.horizontalApertureOffset;
            cam.verticalApertureOffset = updatedOptics.verticalApertureOffset;
            cam.fovYDegrees = updatedOptics.fovYDegrees;
            cam.fovXDegrees = updatedOptics.fovXDegrees;
            cam.nearClip = updatedOptics.nearClip;
            cam.farClip = updatedOptics.farClip;
            cam.isOrthographic = updatedOptics.isOrthographic;
            cam.orthoWidth = updatedOptics.orthoWidth;
            cam.orthoHeight = updatedOptics.orthoHeight;
            anyTransformChanged = true;
        }
    }

    // 6. Update animated volumes (transforms AND time-sampled field/extent attributes)
    for (const auto& vb : m_impl->volumeBindings) {
        if (vb.volumeIndex >= m_volumes.size()) {
            continue;
        }
        const pxr::UsdPrim prim = rawStage->GetPrimAtPath(vb.primPath);
        if (!prim.IsValid()) {
            continue;
        }
        const glm::mat4 newWorldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));
        SceneVolume& vol = m_volumes[vb.volumeIndex];
        if (vb.isTimeVarying && prim.IsA<pxr::UsdVolVolume>()) {
            SceneVolume updatedVol;
            if (VolumeExtractor::extract(pxr::UsdVolVolume(prim), updatedVol, newWorldXf, tc)) {
                updatedVol.visible = vol.visible;
                const bool volDataChanged =
                    updatedVol.dimX != vol.dimX || updatedVol.dimY != vol.dimY || updatedVol.dimZ != vol.dimZ ||
                    updatedVol.densityFilePath != vol.densityFilePath ||
                    updatedVol.emissionFilePath != vol.emissionFilePath || updatedVol.densityGrid != vol.densityGrid ||
                    updatedVol.emissionGrid != vol.emissionGrid ||
                    std::abs(updatedVol.densityScale - vol.densityScale) > 1e-5f ||
                    std::abs(updatedVol.emissionIntensity - vol.emissionIntensity) > 1e-5f;
                const bool volXformChanged = matricesDiffer(vol.transform, updatedVol.transform);
                if (volDataChanged) {
                    vol = std::move(updatedVol);
                    anyGeometryChanged = true;
                } else if (volXformChanged) {
                    vol.transform = updatedVol.transform;
                    vol.invTransform = updatedVol.invTransform;
                    vol.worldBounds = updatedVol.worldBounds;
                    anyTransformChanged = true;
                }
            }
        } else if (matricesDiffer(vol.transform, newWorldXf)) {
            vol.transform = newWorldXf;
            vol.invTransform = safeInverseMat4(newWorldXf);
            vol.worldBounds = transformBounds(vol.localBounds, newWorldXf);
            anyTransformChanged = true;
        }
    }

    if (anyDynamicVertexChanged) {
        m_dynamicVertexMotionSuppressed = false;
        ++m_dynamicVertexRevision;
        if (m_prototypeVertexRevisions.size() < m_prototypes.size()) {
            m_prototypeVertexRevisions.resize(m_prototypes.size(), 0u);
        }
        for (uint32_t pid : m_dirtyDynamicPrototypeIds) {
            if (pid < m_prototypeVertexRevisions.size()) {
                m_prototypeVertexRevisions[pid] = m_dynamicVertexRevision;
            }
        }
    }

    if (anyLightChanged) {
        ++m_lightRevision;
    }

    if (anyTransformChanged || anyDynamicVertexChanged || anyGeometryChanged || anyLightChanged) {
        if (anyTransformChanged || anyDynamicVertexChanged || anyGeometryChanged) {
            recomputeSceneBounds();
        }
        if (anyTransformChanged || anyDynamicVertexChanged) {
            ++m_transformRevision;
        }
        if (anyGeometryChanged) {
            ++m_geometryRevision;
        }
        ++m_revision;
        return true;
    }
    return false;
}

std::string Scene::canonicalPrimPath(const SceneInstance& inst) {
    if (!inst.isPointInstance) {
        return inst.primPath;
    }
    const size_t bracketPos = inst.primPath.find('[');
    if (bracketPos != std::string::npos) {
        return inst.primPath.substr(0, bracketPos);
    }
    return inst.primPath;
}

SelectionItem Scene::selectionItemForInstance(uint32_t sceneInstanceIndex) const {
    if (sceneInstanceIndex >= m_instances.size()) {
        return {};
    }
    const SceneInstance& inst = m_instances[sceneInstanceIndex];
    return SelectionItem{canonicalPrimPath(inst), inst.isPointInstance ? inst.instanceIndex : -1};
}

Bounds Scene::computeSelectionBounds(const SelectionSet& selection) const {
    Bounds result;
    if (selection.empty()) {
        return result;
    }

    for (const SelectionItem& item : selection.items()) {
        if (!item.isValid()) {
            continue;
        }

        Bounds itemVisibleBounds;
        Bounds itemAnyBounds;

        if (item.isPointInstance()) {
            for (const SceneInstance& inst : m_instances) {
                if (!inst.isPointInstance || inst.instanceIndex != item.pointInstanceIndex ||
                    !inst.worldBounds.isValid()) {
                    continue;
                }
                if (canonicalPrimPath(inst) == item.primPath) {
                    itemAnyBounds.expand(inst.worldBounds);
                    if (inst.visible) {
                        itemVisibleBounds.expand(inst.worldBounds);
                    }
                }
            }
        } else {
            for (const SceneInstance& inst : m_instances) {
                if (!inst.worldBounds.isValid()) {
                    continue;
                }
                const std::string canonPath = canonicalPrimPath(inst);
                if (isSameOrDescendantPath(canonPath, item.primPath)) {
                    itemAnyBounds.expand(inst.worldBounds);
                    if (inst.visible) {
                        itemVisibleBounds.expand(inst.worldBounds);
                    }
                }
            }

            for (const SceneVolume& vol : m_volumes) {
                if (!vol.worldBounds.isValid()) {
                    continue;
                }
                if (isSameOrDescendantPath(vol.primPath, item.primPath)) {
                    itemAnyBounds.expand(vol.worldBounds);
                    if (vol.visible) {
                        itemVisibleBounds.expand(vol.worldBounds);
                    }
                }
            }
        }

        if (itemVisibleBounds.isValid()) {
            result.expand(itemVisibleBounds);
            continue;
        }
        if (itemAnyBounds.isValid()) {
            result.expand(itemAnyBounds);
            continue;
        }

        // Fallback to SceneHierarchyNode worldBounds for non-mesh / aggregate prims
        if (!item.isPointInstance()) {
            if (m_impl) {
                const auto it = m_impl->hierarchyPathToIndex.find(item.primPath);
                if (it != m_impl->hierarchyPathToIndex.end() && it->second >= 0 &&
                    static_cast<size_t>(it->second) < m_hierarchy.size()) {
                    const Bounds& hb = m_hierarchy[static_cast<size_t>(it->second)].worldBounds;
                    if (hb.isValid()) {
                        result.expand(hb);
                        continue;
                    }
                }
            } else {
                for (const SceneHierarchyNode& node : m_hierarchy) {
                    if (node.primPath == item.primPath && node.worldBounds.isValid()) {
                        result.expand(node.worldBounds);
                        break;
                    }
                }
            }
        }
    }

    return result;
}

std::optional<RaycastPickHit> Scene::raycastPickCPU(const glm::vec3& rayOrigin, const glm::vec3& rayDir,
                                                    const RaycastPickFilter& filter) const {
    if (!std::isfinite(rayOrigin.x) || !std::isfinite(rayOrigin.y) || !std::isfinite(rayOrigin.z) ||
        !std::isfinite(rayDir.x) || !std::isfinite(rayDir.y) || !std::isfinite(rayDir.z)) {
        return std::nullopt;
    }

    const float dirLen = glm::length(rayDir);
    if (!std::isfinite(dirLen) || dirLen <= 1e-8f) {
        return std::nullopt;
    }
    const glm::vec3 dir = rayDir / dirLen;

    std::unordered_set<uint32_t> excludeSet;
    const bool useExcludeSet = filter.excludeSceneInstances.size() > 16u;
    if (useExcludeSet) {
        excludeSet.reserve(filter.excludeSceneInstances.size());
        for (uint32_t idx : filter.excludeSceneInstances) {
            excludeSet.insert(idx);
        }
    }

    auto isExcluded = [&](uint32_t sceneInstIdx) noexcept -> bool {
        if (filter.excludeSceneInstances.empty()) {
            return false;
        }
        if (useExcludeSet) {
            return excludeSet.contains(sceneInstIdx);
        }
        return std::find(filter.excludeSceneInstances.begin(), filter.excludeSceneInstances.end(), sceneInstIdx) !=
               filter.excludeSceneInstances.end();
    };

    auto isTransparentGlassMat = [this](int32_t matIdx) noexcept -> bool {
        if (matIdx < 0 || static_cast<size_t>(matIdx) >= m_materials.size()) {
            return false;
        }
        const UsdMaterialData& mat = m_materials[static_cast<size_t>(matIdx)];
        return mat.isDielectricGlass || mat.isBacklitTranslucent || mat.transmissionWeight > 0.05f;
    };

    auto rayIntersectsAABB = [](const glm::vec3& origin, const glm::vec3& unitDir, const glm::vec3& boxMin,
                                const glm::vec3& boxMax, float maxT) noexcept -> bool {
        constexpr float kPad = 1e-4f;
        float tNear = -std::numeric_limits<float>::infinity();
        float tFar = maxT;

        for (int axis = 0; axis < 3; ++axis) {
            const float o = origin[axis];
            const float d = unitDir[axis];
            const float mn = boxMin[axis] - kPad;
            const float mx = boxMax[axis] + kPad;
            if (std::abs(d) <= 1e-12f) {
                if (o < mn || o > mx) {
                    return false;
                }
            } else {
                const float invD = 1.0f / d;
                float t0 = (mn - o) * invD;
                float t1 = (mx - o) * invD;
                if (t0 > t1) {
                    std::swap(t0, t1);
                }
                tNear = std::max(tNear, t0);
                tFar = std::min(tFar, t1);
                if (tNear > tFar || tFar < 0.0f) {
                    return false;
                }
            }
        }
        return tFar >= 0.0f && tNear <= maxT;
    };

    auto rayIntersectsTriangle = [](const glm::vec3& origin, const glm::vec3& unitDir, const glm::vec3& v0,
                                    const glm::vec3& v1, const glm::vec3& v2, float& outT) noexcept -> bool {
        constexpr float kDetEps = 1e-9f;
        const glm::vec3 edge1 = v1 - v0;
        const glm::vec3 edge2 = v2 - v0;
        const glm::vec3 pvec = glm::cross(unitDir, edge2);
        const float det = glm::dot(edge1, pvec);
        if (std::abs(det) <= kDetEps) {
            return false;
        }
        const float invDet = 1.0f / det;
        const glm::vec3 tvec = origin - v0;
        const float u = glm::dot(tvec, pvec) * invDet;
        if (u < 0.0f || u > 1.0f) {
            return false;
        }
        const glm::vec3 qvec = glm::cross(tvec, edge1);
        const float v = glm::dot(unitDir, qvec) * invDet;
        if (v < 0.0f || (u + v) > 1.0f) {
            return false;
        }
        const float t = glm::dot(edge2, qvec) * invDet;
        if (!std::isfinite(t) || t <= 0.0f) {
            return false;
        }
        outT = t;
        return true;
    };

    constexpr float kMinRayDistance = 1e-5f;
    float bestDistance = std::numeric_limits<float>::infinity();
    std::optional<RaycastPickHit> bestHit;

    for (uint32_t instIdx = 0; instIdx < static_cast<uint32_t>(m_instances.size()); ++instIdx) {
        const SceneInstance& inst = m_instances[instIdx];
        if (!inst.visible || isExcluded(instIdx)) {
            continue;
        }
        if (inst.prototypeId < 0 || static_cast<size_t>(inst.prototypeId) >= m_prototypes.size()) {
            continue;
        }

        if (inst.worldBounds.isValid() &&
            !rayIntersectsAABB(rayOrigin, dir, inst.worldBounds.getMin(), inst.worldBounds.getMax(), bestDistance)) {
            continue;
        }

        const Mesh& proto = m_prototypes[static_cast<size_t>(inst.prototypeId)];
        const MeshData* meshDataPtr = (inst.meshIndex < m_meshes.size()) ? &m_meshes[inst.meshIndex] : nullptr;
        const std::vector<glm::vec3>& verts = (meshDataPtr != nullptr && !meshDataPtr->getVertices().empty())
                                                  ? meshDataPtr->getVertices()
                                                  : proto.getVertices();
        const std::vector<uint32_t>& indices = (meshDataPtr != nullptr && !meshDataPtr->getIndices().empty())
                                                   ? meshDataPtr->getIndices()
                                                   : proto.getIndices();
        if (verts.empty() || indices.size() < 3u) {
            continue;
        }

        const std::vector<SubMesh>& subMeshes =
            (meshDataPtr != nullptr && !meshDataPtr->subMeshes.empty()) ? meshDataPtr->subMeshes : proto.getSubMeshes();

        bool filterPerSubMesh = false;
        if (filter.skipTransparentGlass) {
            if (subMeshes.size() <= 1u) {
                const int32_t matIdx = (!subMeshes.empty() && subMeshes[0].materialIndex >= 0)
                                           ? subMeshes[0].materialIndex
                                           : inst.materialIndex;
                if (isTransparentGlassMat(matIdx)) {
                    continue;
                }
            } else {
                bool anyOpaqueSubMesh = false;
                bool anyGlassSubMesh = false;
                for (const SubMesh& sm : subMeshes) {
                    const int32_t matIdx = (sm.materialIndex >= 0) ? sm.materialIndex : inst.materialIndex;
                    if (isTransparentGlassMat(matIdx)) {
                        anyGlassSubMesh = true;
                    } else {
                        anyOpaqueSubMesh = true;
                    }
                }
                if (!anyOpaqueSubMesh) {
                    continue;
                }
                filterPerSubMesh = anyGlassSubMesh;
            }
        }

        const float detXf = glm::determinant(inst.transform);
        if (!std::isfinite(detXf) || std::abs(detXf) <= 1e-12f) {
            continue;
        }
        const glm::mat4 invXf = glm::inverse(inst.transform);
        const glm::vec3 localOrigin = glm::vec3(invXf * glm::vec4(rayOrigin, 1.0f));
        const glm::vec3 localDirRaw = glm::vec3(invXf * glm::vec4(dir, 0.0f));
        const float localDirLen = glm::length(localDirRaw);
        if (!std::isfinite(localDirLen) || localDirLen <= 1e-12f) {
            continue;
        }
        const glm::vec3 localDirUnit = localDirRaw / localDirLen;

        auto testIndexRange = [&](size_t startIndex, size_t endIndex) {
            const size_t clampedEnd = std::min(endIndex, indices.size());
            for (size_t i = startIndex; i + 2u < clampedEnd; i += 3u) {
                const uint32_t i0 = indices[i];
                const uint32_t i1 = indices[i + 1u];
                const uint32_t i2 = indices[i + 2u];
                if (i0 >= verts.size() || i1 >= verts.size() || i2 >= verts.size()) {
                    continue;
                }

                float tLocal = 0.0f;
                if (!rayIntersectsTriangle(localOrigin, localDirUnit, verts[i0], verts[i1], verts[i2], tLocal)) {
                    continue;
                }

                const float worldDist = tLocal / localDirLen;
                if (!std::isfinite(worldDist) || worldDist <= kMinRayDistance || worldDist >= bestDistance) {
                    continue;
                }

                const glm::vec3 localHitPos = localOrigin + tLocal * localDirUnit;
                const glm::vec3 worldHitPos = glm::vec3(inst.transform * glm::vec4(localHitPos, 1.0f));

                bestDistance = worldDist;
                bestHit = RaycastPickHit{instIdx, static_cast<uint32_t>(i / 3u), worldDist, worldHitPos,
                                         selectionItemForInstance(instIdx)};
            }
        };

        if (filterPerSubMesh) {
            for (const SubMesh& sm : subMeshes) {
                const int32_t matIdx = (sm.materialIndex >= 0) ? sm.materialIndex : inst.materialIndex;
                if (isTransparentGlassMat(matIdx)) {
                    continue;
                }
                testIndexRange(static_cast<size_t>(sm.indexOffset),
                               static_cast<size_t>(sm.indexOffset) + static_cast<size_t>(sm.indexCount));
            }
        } else {
            testIndexRange(0u, indices.size());
        }
    }

    return bestHit;
}

} // namespace usd_vk
