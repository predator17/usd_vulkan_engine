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

layout(push_constant) uniform SelectionHighlightPush {
    vec2  jitterUV;       // Render-res Halton jitter UV offset (0 when native/no TAAU)
    vec2  invDisplaySize; // 1.0 / displayExtent
    uvec2 renderSize;     // gObjectId dimensions (renderExtent)
    uint  instanceCount;  // Active GPU instance count
    uint  flags;          // bit 0 = enable translucent fill tint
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

void main() {
    if (push.instanceCount == 0u || push.renderSize.x == 0u || push.renderSize.y == 0u) {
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
