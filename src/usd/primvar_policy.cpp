#include "usd/primvar_policy.hpp"

#include <pxr/base/tf/token.h>
#include <pxr/base/vt/array.h>
#include <pxr/usd/usd/attribute.h>
#include <pxr/usd/usd/resolveInfo.h>
#include <pxr/usd/usdGeom/gprim.h>
#include <pxr/usd/usdGeom/primvar.h>
#include <pxr/usd/usdGeom/primvarsAPI.h>
#include <pxr/usd/usdGeom/subset.h>
#include <pxr/usd/usdGeom/tokens.h>

#include <cmath>
#include <cstddef>
#include <string>

namespace usd_vk {

namespace {

enum class PrimvarLookupStatus { NotFound, Authored, Blocked };

bool readBoolOrIntAttr(const pxr::UsdAttribute& attr, pxr::UsdTimeCode timeCode, bool& outVal) {
    if (!attr.IsValid()) {
        return false;
    }
    bool bVal = true;
    if (attr.Get(&bVal, timeCode)) {
        outVal = bVal;
        return true;
    }
    int iVal = 1;
    if (attr.Get(&iVal, timeCode)) {
        outVal = (iVal != 0);
        return true;
    }
    return false;
}

PrimvarLookupStatus lookupInheritedRendererBoolPrimvar(const pxr::UsdPrim& prim, const pxr::TfToken& attrName,
                                                       pxr::UsdTimeCode timeCode, bool& outVal,
                                                       const pxr::UsdPrim& stopAtPrim, bool requireConstantOnSelf) {
    pxr::UsdPrim cur = prim;
    while (cur.IsValid() && !cur.IsPseudoRoot()) {
        const pxr::UsdAttribute attr = cur.GetAttribute(attrName);
        if (attr.IsValid()) {
            const bool requireConstant = requireConstantOnSelf || (cur != prim);
            if (!requireConstant || pxr::UsdGeomPrimvar(attr).GetInterpolation() == pxr::UsdGeomTokens->constant) {
                const pxr::UsdResolveInfo resolveInfo = attr.GetResolveInfo(timeCode);
                if (resolveInfo.ValueIsBlocked()) {
                    return PrimvarLookupStatus::Blocked;
                }
                if (resolveInfo.HasAuthoredValue() && readBoolOrIntAttr(attr, timeCode, outVal)) {
                    return PrimvarLookupStatus::Authored;
                }
            }
        }
        if (stopAtPrim.IsValid() && cur == stopAtPrim) {
            break;
        }
        cur = cur.GetParent();
    }
    return PrimvarLookupStatus::NotFound;
}

bool resolveRendererBoolWithFallback(const pxr::UsdPrim& prim, const pxr::TfToken& attrName, pxr::UsdTimeCode timeCode,
                                     bool& outVal, const pxr::UsdPrim& stopAtPrim,
                                     const pxr::UsdPrim& fallbackContextPrim) {
    const PrimvarLookupStatus localStatus =
        lookupInheritedRendererBoolPrimvar(prim, attrName, timeCode, outVal, stopAtPrim, false);
    if (localStatus == PrimvarLookupStatus::Authored) {
        return true;
    }
    if (localStatus == PrimvarLookupStatus::Blocked) {
        return false;
    }
    if (fallbackContextPrim.IsValid()) {
        const PrimvarLookupStatus fbStatus =
            lookupInheritedRendererBoolPrimvar(fallbackContextPrim, attrName, timeCode, outVal, pxr::UsdPrim(), true);
        return fbStatus == PrimvarLookupStatus::Authored;
    }
    return false;
}

pxr::UsdGeomPrimvar findInheritedPrimvar(const pxr::UsdPrim& prim, const pxr::UsdPrim& gprimPrim,
                                         const pxr::TfToken& primvarName, pxr::UsdTimeCode timeCode,
                                         const pxr::UsdPrim& stopAtPrim) {
    pxr::UsdPrim cur = prim;
    while (cur.IsValid() && !cur.IsPseudoRoot()) {
        const pxr::UsdGeomPrimvarsAPI pvApi(cur);
        const pxr::UsdGeomPrimvar pv = pvApi.GetPrimvar(primvarName);
        if (pv && pv.GetAttr().IsValid()) {
            const bool isProperAncestor = (cur != prim && cur != gprimPrim);
            if (!isProperAncestor || pv.GetInterpolation() == pxr::UsdGeomTokens->constant) {
                const pxr::UsdResolveInfo resolveInfo = pv.GetAttr().GetResolveInfo(timeCode);
                if (resolveInfo.ValueIsBlocked()) {
                    return pxr::UsdGeomPrimvar();
                }
                if (resolveInfo.HasAuthoredValue()) {
                    return pv;
                }
            }
        }
        if (stopAtPrim.IsValid() && cur == stopAtPrim) {
            break;
        }
        cur = cur.GetParent();
    }
    return pxr::UsdGeomPrimvar();
}

} // namespace

bool isPrimHiddenByRendererVisibilityPrimvars(const pxr::UsdPrim& prim, pxr::UsdTimeCode timeCode,
                                              const pxr::UsdPrim& stopAtPrim, const pxr::UsdPrim& fallbackContextPrim) {
    if (!prim.IsValid()) {
        return false;
    }
    bool primaryVis = true;
    if (!resolveRendererBoolWithFallback(prim, pxr::TfToken("primvars:glimpse:visibility:primary"), timeCode,
                                         primaryVis, stopAtPrim, fallbackContextPrim) ||
        primaryVis) {
        return false;
    }
    // Only suppress when shadow visibility is also disabled so shadow-only proxy casters are never dropped.
    bool shadowVis = true;
    return resolveRendererBoolWithFallback(prim, pxr::TfToken("primvars:glimpse:visibility:shadow"), timeCode,
                                           shadowVis, stopAtPrim, fallbackContextPrim) &&
           !shadowVis;
}

bool isHiddenByRendererVisibilityPrimvars(const pxr::UsdPrim& prim, pxr::UsdTimeCode timeCode,
                                          const pxr::UsdPrim& stopAtPrim, const pxr::UsdPrim& fallbackContextPrim) {
    if (!prim.IsValid() || !prim.IsA<pxr::UsdGeomGprim>()) {
        return false;
    }
    return isPrimHiddenByRendererVisibilityPrimvars(prim, timeCode, stopAtPrim, fallbackContextPrim);
}

bool hasTransparentShellPrimvars(const pxr::UsdPrim& prim, pxr::UsdTimeCode timeCode, float& outRepresentativeOpacity,
                                 const pxr::UsdPrim& stopAtPrim) {
    outRepresentativeOpacity = 1.0f;
    const bool isSubset = prim.IsValid() && prim.IsA<pxr::UsdGeomSubset>();
    const pxr::UsdPrim gprimPrim = isSubset ? prim.GetParent() : prim;
    if (!gprimPrim.IsValid() || !gprimPrim.IsA<pxr::UsdGeomGprim>()) {
        return false;
    }

    const pxr::UsdGeomPrimvar shadowModePv =
        findInheritedPrimvar(prim, gprimPrim, pxr::TfToken("glimpse:mode:shadow"), timeCode, stopAtPrim);
    if (!shadowModePv) {
        return false;
    }
    bool isTransparentShadow = false;
    pxr::TfToken shadowModeTok;
    if (shadowModePv.Get(&shadowModeTok, timeCode)) {
        isTransparentShadow = (shadowModeTok == pxr::TfToken("transparent"));
    } else {
        std::string shadowModeStr;
        if (shadowModePv.Get(&shadowModeStr, timeCode)) {
            isTransparentShadow = (shadowModeStr == "transparent");
        }
    }
    if (!isTransparentShadow) {
        return false;
    }

    const pxr::UsdGeomPrimvar opPv =
        findInheritedPrimvar(prim, gprimPrim, pxr::TfToken("displayOpacity"), timeCode, stopAtPrim);
    if (!opPv) {
        return false;
    }

    pxr::VtFloatArray opArr;
    if (opPv.ComputeFlattened(&opArr, timeCode) && !opArr.empty()) {
        size_t validCount = 0u;
        size_t partialCount = 0u;
        double partialSum = 0.0;

        auto accumulateOpacity = [&](float v) {
            if (std::isfinite(v) && v >= 0.0f) {
                ++validCount;
                if (v < 0.99f) {
                    ++partialCount;
                    partialSum += static_cast<double>(v);
                }
            }
        };

        if (isSubset && opPv.GetAttr().GetPrim() == gprimPrim &&
            opPv.GetInterpolation() == pxr::UsdGeomTokens->uniform) {
            const pxr::UsdGeomSubset subset(prim);
            pxr::TfToken elemType = pxr::UsdGeomTokens->face;
            subset.GetElementTypeAttr().Get(&elemType);
            if (elemType == pxr::UsdGeomTokens->face) {
                pxr::VtIntArray subsetFaces;
                if (!subset.GetIndicesAttr().Get(&subsetFaces, timeCode) || subsetFaces.empty()) {
                    return false;
                }
                for (int faceIdx : subsetFaces) {
                    if (faceIdx >= 0 && static_cast<size_t>(faceIdx) < opArr.size()) {
                        accumulateOpacity(opArr[static_cast<size_t>(faceIdx)]);
                    }
                }
            } else {
                for (float v : opArr) {
                    accumulateOpacity(v);
                }
            }
        } else {
            for (float v : opArr) {
                accumulateOpacity(v);
            }
        }

        // Require >= 25% of evaluated elements to be partial-opacity so a single stray 0.0 face/vertex
        // or an unreferenced indexed palette entry never converts an opaque mesh into glass.
        if (validCount > 0u && partialCount * 4u >= validCount) {
            outRepresentativeOpacity = static_cast<float>(partialSum / static_cast<double>(partialCount));
            return true;
        }
        return false;
    }

    float scalarOp = 1.0f;
    if (opPv.Get(&scalarOp, timeCode) && std::isfinite(scalarOp) && scalarOp >= 0.0f && scalarOp < 0.99f) {
        outRepresentativeOpacity = scalarOp;
        return true;
    }
    return false;
}

} // namespace usd_vk
