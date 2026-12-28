#version 460

// ============================================================================
// Post-Tonemap Jitter-Compensated Selection Outline & Fill Overlay (GLSL 460)
//  - Reuses tonemap.vert fullscreen triangle
//  - Compensates TAAU Halton (2,3) jitter via clamp(inUV - push.jitterUV, 0, 1)
//  - 21-tap circular neighborhood (dx,dy in [-2,2], dx^2+dy^2 <= 5) for crisp
//    2-2.5 px anti-aliased outer silhouette outline
//  - Primary selection orange (#FF7A1A) wins over secondary cyan (#38BDF8)
//  - Subtle ~10% translucent fill tint + 1-px viewport-edge rim
//  - Outputs linear colors directly to B8G8R8A8_SRGB swapchain (alpha blended)
// ============================================================================

layout(location = 0) in vec2 inUV;

layout(set = 0, binding = 0) uniform usampler2D gObjectId;
layout(std430, set = 0, binding = 1) readonly buffer SelectionMaskBuffer {
    uint selectionMaskWords[];
};
layout(set = 0, binding = 2) uniform sampler2D resolvedSelectionMask;

layout(push_constant) uniform SelectionHighlightPush {
    vec2  jitterUV;       // Render-res Halton jitter UV offset (0 when native/no TAAU)
    vec2  invDisplaySize; // 1.0 / displayExtent
    uvec2 renderSize;     // gObjectId dimensions (renderExtent)
    uint  instanceCount;  // Active GPU instance count
    uint  flags;          // bit 0 = enable translucent fill tint, bit 1 = use display-res TAAU resolved mask
} push;

layout(location = 0) out vec4 outColor;

// Exact IEC 61966-2-1 sRGB -> linear conversions for hardware SRGB swapchain:
//   Primary   #FF7A1A = sRGB(1.000000, 0.478431, 0.101961) -> linear(1.000000, 0.194618, 0.010330)
//   Secondary #38BDF8 = sRGB(0.219608, 0.741176, 0.972549) -> linear(0.039546, 0.508881, 0.938686)
const vec3 PRIMARY_COLOR_LINEAR   = vec3(1.000000, 0.194618, 0.010330);
const vec3 SECONDARY_COLOR_LINEAR = vec3(0.039546, 0.508881, 0.938686);

uint getSelectionState(uint objIdPlusOne) {
    if (objIdPlusOne == 0u) {
        return 0u;
    }
    uint instId = objIdPlusOne - 1u;
    if (instId >= push.instanceCount) {
        return 0u;
    }
    uint wordIdx = instId >> 4u;
    if (wordIdx >= uint(selectionMaskWords.length())) {
        return 0u;
    }
    uint bitShift = (instId & 15u) * 2u;
    return (selectionMaskWords[wordIdx] >> bitShift) & 3u;
}

uint sampleStateAtDisplayOffset(vec2 baseCompUV, vec2 offsetDisplayPx, ivec2 maxRenderPx) {
    vec2 sampleUV = baseCompUV + offsetDisplayPx * push.invDisplaySize;
    if (any(lessThan(sampleUV, vec2(0.0))) || any(greaterThan(sampleUV, vec2(1.0)))) {
        return 0u;
    }
    ivec2 rc = clamp(ivec2(floor(sampleUV * vec2(push.renderSize))), ivec2(0), maxRenderPx);
    return getSelectionState(texelFetch(gObjectId, rc, 0).r);
}

vec2 sampleResolvedMaskAtOffset(vec2 offsetDisplayPx) {
    vec2 sampleUV = inUV + offsetDisplayPx * push.invDisplaySize;
    if (any(lessThan(sampleUV, vec2(0.0))) || any(greaterThan(sampleUV, vec2(1.0)))) {
        return vec2(0.0);
    }
    return clamp(textureLod(resolvedSelectionMask, sampleUV, 0.0).rg, vec2(0.0), vec2(1.0));
}

void main() {
    if (push.instanceCount == 0u || push.renderSize.x == 0u || push.renderSize.y == 0u) {
        discard;
    }

    // Display-resolution temporally resolved mask path (Issue #35):
    // eliminates +/-1 display-px Halton jitter crawl under TAAU 0.67x / 0.50x while keeping
    // crisp saturated outer core, smooth AA, 1-px thin-rod survival, and primary-over-secondary priority!
    if ((push.flags & 2u) != 0u) {
        vec2  cCov  = clamp(textureLod(resolvedSelectionMask, inUV, 0.0).rg, vec2(0.0), vec2(1.0));
        float cPrim = cCov.r;
        float cSec  = cCov.g;

        float maxPrimOutline = 0.0;
        float maxSecOutline  = 0.0;

        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                int d2 = dx * dx + dy * dy;
                if (d2 > 5) {
                    continue;
                }
                vec2  nCov  = (d2 == 0) ? cCov : sampleResolvedMaskAtOffset(vec2(float(dx), float(dy)));
                float dist  = sqrt(float(d2));
                float ringW = 1.0 - smoothstep(1.55, 2.55, dist);
                // Smooth coverage support lets thin 1-px rods (cov ~ 0.20..0.35) survive cleanly
                // while solid silhouettes (cov >= 0.42) reach saturated alpha = 1.0 across the core band!
                maxPrimOutline = max(maxPrimOutline, smoothstep(0.14, 0.42, nCov.r) * ringW);
                maxSecOutline  = max(maxSecOutline,  smoothstep(0.14, 0.42, nCov.g) * ringW);
            }
        }

        // Primary outer silhouette (also wins cleanly over secondary interior border)
        float outsidePrim = 1.0 - smoothstep(0.35, 0.65, cPrim);
        float primBorder  = maxPrimOutline * outsidePrim;
        if (primBorder > 0.02) {
            outColor = vec4(PRIMARY_COLOR_LINEAR, clamp(primBorder, 0.0, 1.0));
            return;
        }

        // Secondary outer silhouette (unselected exterior only)
        float outsideAny = 1.0 - smoothstep(0.35, 0.65, cPrim + cSec);
        float secBorder  = maxSecOutline * outsideAny;
        if (secBorder > 0.02) {
            outColor = vec4(SECONDARY_COLOR_LINEAR, clamp(secBorder, 0.0, 1.0));
            return;
        }

        float maxCenter = max(cPrim, cSec);
        if (maxCenter > 0.15) {
            vec3 selColor = (cPrim >= cSec) ? PRIMARY_COLOR_LINEAR : SECONDARY_COLOR_LINEAR;

            vec2 edgeMargin = push.invDisplaySize * 1.5;
            bool onViewportEdge = (inUV.x < edgeMargin.x) || (inUV.x > 1.0 - edgeMargin.x) ||
                                  (inUV.y < edgeMargin.y) || (inUV.y > 1.0 - edgeMargin.y);
            if (onViewportEdge) {
                float rimA = 0.90 * smoothstep(0.15, 0.45, maxCenter);
                outColor = vec4(selColor, rimA);
                return;
            }

            if ((push.flags & 1u) != 0u) {
                float fillA = 0.10 * smoothstep(0.35, 0.65, maxCenter);
                if (fillA > 0.005) {
                    outColor = vec4(selColor, fillA);
                    return;
                }
            }
        }
        discard;
    }

    ivec2 maxRenderPx = max(ivec2(push.renderSize) - ivec2(1), ivec2(0));
    vec2 baseCompUV   = clamp(inUV - push.jitterUV, vec2(0.0), vec2(1.0));
    ivec2 centerRc    = clamp(ivec2(floor(baseCompUV * vec2(push.renderSize))), ivec2(0), maxRenderPx);
    uint centerState  = getSelectionState(texelFetch(gObjectId, centerRc, 0).r);

    // 21-tap circular neighborhood (center + 20 neighbors with dx^2 + dy^2 <= 5)
    int minPrimaryD2   = 99;
    int minSecondaryD2 = 99;

    if (centerState != 2u) {
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                int d2 = dx * dx + dy * dy;
                if (d2 == 0 || d2 > 5) {
                    continue;
                }
                uint s = sampleStateAtDisplayOffset(baseCompUV, vec2(float(dx), float(dy)), maxRenderPx);
                if (s == 2u) {
                    minPrimaryD2 = min(minPrimaryD2, d2);
                } else if (s == 1u) {
                    minSecondaryD2 = min(minSecondaryD2, d2);
                }
            }
        }
    }

    // Outer silhouette outline (unselected pixel adjacent to selected object,
    // or secondary pixel directly bordering a primary object)
    if (centerState == 0u) {
        if (minPrimaryD2 <= 5) {
            float dist  = sqrt(float(minPrimaryD2));
            float alpha = 1.0 - smoothstep(1.65, 2.55, dist);
            outColor = vec4(PRIMARY_COLOR_LINEAR, clamp(alpha, 0.0, 1.0));
            return;
        }
        if (minSecondaryD2 <= 5) {
            float dist  = sqrt(float(minSecondaryD2));
            float alpha = 1.0 - smoothstep(1.65, 2.55, dist);
            outColor = vec4(SECONDARY_COLOR_LINEAR, clamp(alpha, 0.0, 1.0));
            return;
        }
        discard;
    }

    // Primary orange outline still wins where a primary silhouette overlaps a secondary interior
    if (centerState == 1u && minPrimaryD2 <= 5) {
        float dist  = sqrt(float(minPrimaryD2));
        float alpha = 1.0 - smoothstep(1.65, 2.55, dist);
        outColor = vec4(PRIMARY_COLOR_LINEAR, clamp(alpha, 0.0, 1.0));
        return;
    }

    vec3 selColor = (centerState == 2u) ? PRIMARY_COLOR_LINEAR : SECONDARY_COLOR_LINEAR;

    // 1-px viewport-edge rim when a selected object is clipped by the viewport border
    vec2 edgeMargin = push.invDisplaySize * 1.5;
    bool onViewportEdge = (inUV.x < edgeMargin.x) || (inUV.x > 1.0 - edgeMargin.x) ||
                          (inUV.y < edgeMargin.y) || (inUV.y > 1.0 - edgeMargin.y);
    if (onViewportEdge) {
        outColor = vec4(selColor, 0.90);
        return;
    }

    // Subtle ~10% translucent interior fill tint
    if ((push.flags & 1u) != 0u) {
        outColor = vec4(selColor, 0.10);
        return;
    }

    discard;
}
