#include "render/gi/scene_gpu_bridge.hpp"
#include "render/vulkan_context.hpp"

#include <MaterialXCore/Document.h>
#include <MaterialXCore/Material.h>
#include <MaterialXCore/Node.h>
#include <MaterialXFormat/File.h>
#include <MaterialXFormat/XmlIo.h>

#include <glm/gtc/constants.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <unordered_map>

namespace mx = MaterialX;

namespace usd_vk {

namespace {

// ============================================================================
// Procedural MaterialX NodeGraph Evaluator (Deterministic 2D/3D Noise + DAG)
// ============================================================================

inline uint32_t hashU32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

inline uint32_t hashInt3(int x, int y, int z) {
    uint32_t h = hashU32(static_cast<uint32_t>(x) * 374761393u +
                         static_cast<uint32_t>(y) * 668265263u +
                         static_cast<uint32_t>(z) * 2147483647u);
    return h;
}

inline float hashFloat01(int x, int y, int z) {
    return static_cast<float>(hashInt3(x, y, z) & 0x00FFFFFFu) / 16777216.0f;
}

inline glm::vec3 hashVec3(int x, int y, int z) {
    const uint32_t h0 = hashInt3(x, y, z);
    const uint32_t h1 = hashU32(h0 ^ 0x9e3779b9u);
    const uint32_t h2 = hashU32(h1 ^ 0x85ebca6bu);
    return glm::vec3(
        static_cast<float>(h0 & 0x00FFFFFFu) / 16777216.0f,
        static_cast<float>(h1 & 0x00FFFFFFu) / 16777216.0f,
        static_cast<float>(h2 & 0x00FFFFFFu) / 16777216.0f);
}

inline float fadeCurve(float t) {
    return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

// Smooth 2D signed gradient/value noise in [-1, 1]
float perlinNoise2D(glm::vec2 p) {
    const int x0 = static_cast<int>(std::floor(p.x));
    const int y0 = static_cast<int>(std::floor(p.y));
    const float fx = p.x - static_cast<float>(x0);
    const float fy = p.y - static_cast<float>(y0);
    const float u = fadeCurve(fx);
    const float v = fadeCurve(fy);

    auto grad2 = [](int ix, int iy, float dx, float dy) -> float {
        const float angle = hashFloat01(ix, iy, 17) * glm::two_pi<float>();
        return std::cos(angle) * dx + std::sin(angle) * dy;
    };

    const float n00 = grad2(x0,     y0,     fx,        fy);
    const float n10 = grad2(x0 + 1, y0,     fx - 1.0f, fy);
    const float n01 = grad2(x0,     y0 + 1, fx,        fy - 1.0f);
    const float n11 = grad2(x0 + 1, y0 + 1, fx - 1.0f, fy - 1.0f);

    const float nx0 = glm::mix(n00, n10, u);
    const float nx1 = glm::mix(n01, n11, u);
    return glm::mix(nx0, nx1, v) * 1.41421356f;
}

// Smooth 3D gradient Perlin noise in [-1, 1]
float perlinNoise3D(glm::vec3 p) {
    const int x0 = static_cast<int>(std::floor(p.x));
    const int y0 = static_cast<int>(std::floor(p.y));
    const int z0 = static_cast<int>(std::floor(p.z));
    const float fx = p.x - static_cast<float>(x0);
    const float fy = p.y - static_cast<float>(y0);
    const float fz = p.z - static_cast<float>(z0);

    const float u = fadeCurve(fx);
    const float v = fadeCurve(fy);
    const float w = fadeCurve(fz);

    auto grad3 = [](int ix, int iy, int iz, float dx, float dy, float dz) -> float {
        glm::vec3 g = hashVec3(ix, iy, iz) * 2.0f - glm::vec3(1.0f);
        const float len = glm::length(g);
        if (len > 1e-4f) {
            g /= len;
        }
        return g.x * dx + g.y * dy + g.z * dz;
    };

    const float c000 = grad3(x0,     y0,     z0,     fx,        fy,        fz);
    const float c100 = grad3(x0 + 1, y0,     z0,     fx - 1.0f, fy,        fz);
    const float c010 = grad3(x0,     y0 + 1, z0,     fx,        fy - 1.0f, fz);
    const float c110 = grad3(x0 + 1, y0 + 1, z0,     fx - 1.0f, fy - 1.0f, fz);
    const float c001 = grad3(x0,     y0,     z0 + 1, fx,        fy,        fz - 1.0f);
    const float c101 = grad3(x0 + 1, y0,     z0 + 1, fx - 1.0f, fy,        fz - 1.0f);
    const float c011 = grad3(x0,     y0 + 1, z0 + 1, fx,        fy - 1.0f, fz - 1.0f);
    const float c111 = grad3(x0 + 1, y0 + 1, z0 + 1, fx - 1.0f, fy - 1.0f, fz - 1.0f);

    const float x00 = glm::mix(c000, c100, u);
    const float x10 = glm::mix(c010, c110, u);
    const float x01 = glm::mix(c001, c101, u);
    const float x11 = glm::mix(c011, c111, u);
    const float y0v = glm::mix(x00, x10, v);
    const float y1v = glm::mix(x01, x11, v);
    return glm::mix(y0v, y1v, w) * 1.45f;
}

float fractalNoise3D(glm::vec3 p, float amplitude, int octaves, float lacunarity, float diminish) {
    float sum  = 0.0f;
    float amp  = amplitude;
    glm::vec3 pos = p;
    const int n = std::clamp(octaves, 1, 8);
    for (int i = 0; i < n; ++i) {
        sum += amp * perlinNoise3D(pos);
        pos *= lacunarity;
        amp *= diminish;
    }
    return sum;
}

float worleyNoise3D(glm::vec3 p, float jitter) {
    const int ix = static_cast<int>(std::floor(p.x));
    const int iy = static_cast<int>(std::floor(p.y));
    const int iz = static_cast<int>(std::floor(p.z));
    const float jit = std::clamp(jitter, 0.0f, 1.0f);

    float minDist2 = 10.0f;
    for (int dz = -1; dz <= 1; ++dz) {
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                const int cx = ix + dx;
                const int cy = iy + dy;
                const int cz = iz + dz;
                const glm::vec3 rnd = hashVec3(cx, cy, cz);
                const glm::vec3 pt = glm::vec3(static_cast<float>(cx),
                                               static_cast<float>(cy),
                                               static_cast<float>(cz)) +
                                     glm::vec3(0.5f) + (rnd - glm::vec3(0.5f)) * jit;
                const glm::vec3 d = pt - p;
                minDist2 = std::min(minDist2, glm::dot(d, d));
            }
        }
    }
    return std::sqrt(minDist2);
}

struct MtlxEvalValue {
    glm::vec4 v{0.0f};
    int comps = 1; // 1=float, 2=vec2, 3=vec3/color3, 4=vec4/color4
};

struct MtlxEvalContext {
    glm::vec2 uv{0.0f};
    glm::vec3 objPos{0.0f};
};

MtlxEvalValue parseMtlxInputValue(const mx::InputPtr& inp) {
    MtlxEvalValue out{};
    if (!inp) {
        return out;
    }
    mx::ValuePtr val = inp->getValue();
    if (!val) {
        return out;
    }
    if (val->isA<float>()) {
        const float f = val->asA<float>();
        out.v = glm::vec4(f, f, f, f);
        out.comps = 1;
    } else if (val->isA<int>()) {
        const float f = static_cast<float>(val->asA<int>());
        out.v = glm::vec4(f, f, f, f);
        out.comps = 1;
    } else if (val->isA<mx::Vector2>()) {
        const mx::Vector2 v2 = val->asA<mx::Vector2>();
        out.v = glm::vec4(v2[0], v2[1], 0.0f, 0.0f);
        out.comps = 2;
    } else if (val->isA<mx::Vector3>()) {
        const mx::Vector3 v3 = val->asA<mx::Vector3>();
        out.v = glm::vec4(v3[0], v3[1], v3[2], 1.0f);
        out.comps = 3;
    } else if (val->isA<mx::Color3>()) {
        const mx::Color3 c3 = val->asA<mx::Color3>();
        out.v = glm::vec4(c3[0], c3[1], c3[2], 1.0f);
        out.comps = 3;
    } else if (val->isA<mx::Color4>()) {
        const mx::Color4 c4 = val->asA<mx::Color4>();
        out.v = glm::vec4(c4[0], c4[1], c4[2], c4[3]);
        out.comps = 4;
    }
    return out;
}

MtlxEvalValue evalMtlxNode(const mx::NodePtr& node,
                           const std::string& outputName,
                           const MtlxEvalContext& ctx,
                           int depth = 0);

MtlxEvalValue evalMtlxInput(const mx::NodePtr& node,
                            const char* inputName,
                            const MtlxEvalValue& fallback,
                            const MtlxEvalContext& ctx,
                            int depth) {
    if (!node || depth > 24) {
        return fallback;
    }
    mx::InputPtr inp = node->getInput(inputName);
    if (!inp) {
        return fallback;
    }
    if (mx::NodePtr up = inp->getConnectedNode()) {
        return evalMtlxNode(up, inp->getOutputString(), ctx, depth + 1);
    }
    if (inp->hasNodeGraphString()) {
        if (mx::OutputPtr ngOut = inp->getConnectedOutput()) {
            if (mx::NodePtr up = ngOut->getConnectedNode()) {
                return evalMtlxNode(up, ngOut->getOutputString(), ctx, depth + 1);
            }
        }
    }
    if (inp->getValue()) {
        return parseMtlxInputValue(inp);
    }
    return fallback;
}

MtlxEvalValue evalMtlxNode(const mx::NodePtr& node,
                           const std::string& outputName,
                           const MtlxEvalContext& ctx,
                           int depth) {
    MtlxEvalValue res{};
    if (!node || depth > 24) {
        return res;
    }

    const std::string& cat = node->getCategory();
    const MtlxEvalValue zero{glm::vec4(0.0f), 1};
    const MtlxEvalValue one{glm::vec4(1.0f), 1};

    if (cat == "texcoord") {
        res.v = glm::vec4(ctx.uv.x, ctx.uv.y, 0.0f, 0.0f);
        res.comps = 2;
        return res;
    }
    if (cat == "position") {
        res.v = glm::vec4(ctx.objPos, 1.0f);
        res.comps = 3;
        return res;
    }
    if (cat == "constant") {
        return evalMtlxInput(node, "value", zero, ctx, depth);
    }
    if (cat == "multiply") {
        auto a = evalMtlxInput(node, "in1", one, ctx, depth);
        auto b = evalMtlxInput(node, "in2", one, ctx, depth);
        res.comps = std::max(a.comps, b.comps);
        res.v = (b.comps == 1) ? (a.v * b.v.x)
              : (a.comps == 1) ? (a.v.x * b.v)
                               : (a.v * b.v);
        return res;
    }
    if (cat == "add") {
        auto a = evalMtlxInput(node, "in1", zero, ctx, depth);
        auto b = evalMtlxInput(node, "in2", zero, ctx, depth);
        res.comps = std::max(a.comps, b.comps);
        res.v = (b.comps == 1) ? (a.v + glm::vec4(b.v.x))
              : (a.comps == 1) ? (glm::vec4(a.v.x) + b.v)
                               : (a.v + b.v);
        return res;
    }
    if (cat == "subtract") {
        auto a = evalMtlxInput(node, "in1", zero, ctx, depth);
        auto b = evalMtlxInput(node, "in2", zero, ctx, depth);
        res.comps = std::max(a.comps, b.comps);
        res.v = a.v - b.v;
        return res;
    }
    if (cat == "divide") {
        auto a = evalMtlxInput(node, "in1", zero, ctx, depth);
        auto b = evalMtlxInput(node, "in2", one, ctx, depth);
        res.comps = std::max(a.comps, b.comps);
        for (int i = 0; i < 4; ++i) {
            const float denom = (b.comps == 1) ? b.v.x : b.v[i];
            res.v[i] = (std::abs(denom) > 1e-6f) ? (a.v[i] / denom) : 0.0f;
        }
        return res;
    }
    if (cat == "floor") {
        auto a = evalMtlxInput(node, "in", zero, ctx, depth);
        res.comps = a.comps;
        res.v = glm::floor(a.v);
        return res;
    }
    if (cat == "ceil") {
        auto a = evalMtlxInput(node, "in", zero, ctx, depth);
        res.comps = a.comps;
        res.v = glm::ceil(a.v);
        return res;
    }
    if (cat == "fract") {
        auto a = evalMtlxInput(node, "in", zero, ctx, depth);
        res.comps = a.comps;
        res.v = glm::fract(a.v);
        return res;
    }
    if (cat == "absval") {
        auto a = evalMtlxInput(node, "in", zero, ctx, depth);
        res.comps = a.comps;
        res.v = glm::abs(a.v);
        return res;
    }
    if (cat == "modulo") {
        auto a = evalMtlxInput(node, "in1", zero, ctx, depth);
        auto b = evalMtlxInput(node, "in2", one, ctx, depth);
        res.comps = a.comps;
        for (int i = 0; i < 4; ++i) {
            const float m = std::max((b.comps == 1) ? b.v.x : b.v[i], 1e-6f);
            float r = std::fmod(a.v[i], m);
            if (r < 0.0f) {
                r += m;
            }
            res.v[i] = r;
        }
        return res;
    }
    if (cat == "separate2" || cat == "separate3" || cat == "separate4") {
        auto a = evalMtlxInput(node, "in", zero, ctx, depth);
        float c = a.v.x;
        if (outputName == "outy" || outputName == "outg") {
            c = a.v.y;
        } else if (outputName == "outz" || outputName == "outb") {
            c = a.v.z;
        } else if (outputName == "outw" || outputName == "outa") {
            c = a.v.w;
        }
        res.v = glm::vec4(c);
        res.comps = 1;
        return res;
    }
    if (cat == "mix") {
        auto fg = evalMtlxInput(node, "fg", one, ctx, depth);
        auto bg = evalMtlxInput(node, "bg", zero, ctx, depth);
        auto m  = evalMtlxInput(node, "mix", zero, ctx, depth);
        const float t = std::clamp(m.v.x, 0.0f, 1.0f);
        res.comps = std::max(fg.comps, bg.comps);
        res.v = glm::mix(bg.v, fg.v, t);
        return res;
    }
    if (cat == "remap") {
        auto inV    = evalMtlxInput(node, "in", zero, ctx, depth);
        auto inLow  = evalMtlxInput(node, "inlow", zero, ctx, depth);
        auto inHigh = evalMtlxInput(node, "inhigh", one, ctx, depth);
        auto outLow = evalMtlxInput(node, "outlow", zero, ctx, depth);
        auto outHi  = evalMtlxInput(node, "outhigh", one, ctx, depth);
        res.comps = inV.comps;
        for (int i = 0; i < 4; ++i) {
            const float denom = std::max(std::abs(inHigh.v[i] - inLow.v[i]), 1e-6f);
            const float sign = (inHigh.v[i] >= inLow.v[i]) ? 1.0f : -1.0f;
            const float t = (inV.v[i] - inLow.v[i]) / (sign * denom);
            res.v[i] = glm::mix(outLow.v[i], outHi.v[i], t);
        }
        return res;
    }
    if (cat == "smoothstep") {
        auto inV = evalMtlxInput(node, "in", zero, ctx, depth);
        auto lo  = evalMtlxInput(node, "low", zero, ctx, depth);
        auto hi  = evalMtlxInput(node, "high", one, ctx, depth);
        res.comps = inV.comps;
        for (int i = 0; i < 4; ++i) {
            const float denom = std::max(hi.v[i] - lo.v[i], 1e-6f);
            const float t = std::clamp((inV.v[i] - lo.v[i]) / denom, 0.0f, 1.0f);
            res.v[i] = t * t * (3.0f - 2.0f * t);
        }
        return res;
    }
    if (cat == "clamp") {
        auto inV = evalMtlxInput(node, "in", zero, ctx, depth);
        auto lo  = evalMtlxInput(node, "low", zero, ctx, depth);
        auto hi  = evalMtlxInput(node, "high", one, ctx, depth);
        res.comps = inV.comps;
        res.v = glm::clamp(inV.v, lo.v, hi.v);
        return res;
    }
    if (cat == "noise2d") {
        auto amp   = evalMtlxInput(node, "amplitude", one, ctx, depth);
        auto pivot = evalMtlxInput(node, "pivot", zero, ctx, depth);
        MtlxEvalValue defUv{glm::vec4(ctx.uv.x, ctx.uv.y, 0.0f, 0.0f), 2};
        auto tc = evalMtlxInput(node, "texcoord", defUv, ctx, depth);
        const float n = perlinNoise2D(glm::vec2(tc.v.x, tc.v.y)) * amp.v.x + pivot.v.x;
        res.v = glm::vec4(n);
        res.comps = 1;
        return res;
    }
    if (cat == "noise3d") {
        auto amp   = evalMtlxInput(node, "amplitude", one, ctx, depth);
        auto pivot = evalMtlxInput(node, "pivot", zero, ctx, depth);
        MtlxEvalValue defPos{glm::vec4(ctx.objPos, 1.0f), 3};
        auto pos = evalMtlxInput(node, "position", defPos, ctx, depth);
        const float n = perlinNoise3D(glm::vec3(pos.v)) * amp.v.x + pivot.v.x;
        res.v = glm::vec4(n);
        res.comps = 1;
        return res;
    }
    if (cat == "fractal3d") {
        auto amp = evalMtlxInput(node, "amplitude", one, ctx, depth);
        MtlxEvalValue defOct{glm::vec4(3.0f), 1};
        MtlxEvalValue defLac{glm::vec4(2.0f), 1};
        MtlxEvalValue defDim{glm::vec4(0.5f), 1};
        auto oct = evalMtlxInput(node, "octaves", defOct, ctx, depth);
        auto lac = evalMtlxInput(node, "lacunarity", defLac, ctx, depth);
        auto dim = evalMtlxInput(node, "diminish", defDim, ctx, depth);
        MtlxEvalValue defPos{glm::vec4(ctx.objPos, 1.0f), 3};
        auto pos = evalMtlxInput(node, "position", defPos, ctx, depth);
        const float f = fractalNoise3D(glm::vec3(pos.v),
                                       amp.v.x,
                                       static_cast<int>(std::round(oct.v.x)),
                                       lac.v.x,
                                       dim.v.x);
        res.v = glm::vec4(f);
        res.comps = 1;
        return res;
    }
    if (cat == "worleynoise3d") {
        MtlxEvalValue defJit{glm::vec4(1.0f), 1};
        auto jit = evalMtlxInput(node, "jitter", defJit, ctx, depth);
        MtlxEvalValue defPos{glm::vec4(ctx.objPos, 1.0f), 3};
        auto pos = evalMtlxInput(node, "position", defPos, ctx, depth);
        const float w = worleyNoise3D(glm::vec3(pos.v), jit.v.x);
        res.v = glm::vec4(w);
        res.comps = 1;
        return res;
    }
    if (cat == "heighttonormal") {
        auto scaleVal = evalMtlxInput(node, "scale", one, ctx, depth);
        const float eps = 1.0f / 256.0f;
        MtlxEvalContext cxP = ctx; cxP.uv.x += eps;
        MtlxEvalContext cxM = ctx; cxM.uv.x -= eps;
        MtlxEvalContext cyP = ctx; cyP.uv.y += eps;
        MtlxEvalContext cyM = ctx; cyM.uv.y -= eps;
        const float hXP = evalMtlxInput(node, "in", zero, cxP, depth).v.x;
        const float hXM = evalMtlxInput(node, "in", zero, cxM, depth).v.x;
        const float hYP = evalMtlxInput(node, "in", zero, cyP, depth).v.x;
        const float hYM = evalMtlxInput(node, "in", zero, cyM, depth).v.x;
        const float dhdx = (hXP - hXM) * 0.5f * scaleVal.v.x * 18.0f;
        const float dhdy = (hYP - hYM) * 0.5f * scaleVal.v.x * 18.0f;
        const glm::vec3 n = glm::normalize(glm::vec3(-dhdx, -dhdy, 1.0f));
        // Encode tangent-space normal into [0, 1] as MaterialX heighttonormal outputs
        res.v = glm::vec4(n * 0.5f + glm::vec3(0.5f), 1.0f);
        res.comps = 3;
        return res;
    }
    if (cat == "normalmap") {
        // Return tangent-space [0,1] normal directly for our tangent-space normal map texture slot
        auto tsNorm = evalMtlxInput(node, "in", MtlxEvalValue{glm::vec4(0.5f, 0.5f, 1.0f, 1.0f), 3}, ctx, depth);
        auto scaleVal = evalMtlxInput(node, "scale", one, ctx, depth);
        glm::vec3 n = glm::vec3(tsNorm.v) * 2.0f - glm::vec3(1.0f);
        n.x *= scaleVal.v.x;
        n.y *= scaleVal.v.x;
        n = glm::normalize(glm::vec3(n.x, n.y, std::max(n.z, 0.05f)));
        res.v = glm::vec4(n * 0.5f + glm::vec3(0.5f), 1.0f);
        res.comps = 3;
        return res;
    }

    return res;
}

OpenPBRParams convertUsdMaterialToOpenPBR(const UsdMaterialData& src) {
    OpenPBRParams p{};
    p.baseWeight           = src.baseWeight;
    p.baseColor            = src.baseColor;
    p.baseDiffuseRoughness = src.baseDiffuseRoughness;
    p.baseMetalness        = src.baseMetalness;

    p.specularWeight     = src.specularWeight;
    p.specularColor      = src.specularColor;
    p.specularRoughness  = src.specularRoughness;
    p.specularIOR        = src.specularIOR;
    p.specularAnisotropy = src.specularAnisotropy;

    p.transmissionWeight            = src.transmissionWeight;
    p.transmissionColor             = src.transmissionColor;
    p.transmissionDepth             = src.transmissionDepth;
    p.transmissionScatter           = src.transmissionScatter;
    p.transmissionScatterAnisotropy = src.transmissionScatterAnisotropy;
    p.transmissionDispersionScale   = src.transmissionDispersionScale;
    p.transmissionDispersionAbbe    = src.transmissionDispersionAbbeNumber;

    p.subsurfaceWeight            = src.subsurfaceWeight;
    p.subsurfaceColor             = src.subsurfaceColor;
    p.subsurfaceRadius            = src.subsurfaceRadius;
    p.subsurfaceRadiusScale       = src.subsurfaceRadiusScale;
    p.subsurfaceScatterAnisotropy = src.subsurfaceScatterAnisotropy;

    p.coatWeight     = src.coatWeight;
    p.coatColor      = src.coatColor;
    p.coatRoughness  = src.coatRoughness;
    p.coatAnisotropy = src.coatRoughnessAnisotropy;
    p.coatIOR        = src.coatIOR;
    p.coatDarkening  = src.coatDarkening;

    p.fuzzWeight    = src.fuzzWeight;
    p.fuzzColor     = src.fuzzColor;
    p.fuzzRoughness = src.fuzzRoughness;

    p.thinFilmWeight    = src.thinFilmWeight;
    p.thinFilmThickness = src.thinFilmThickness;
    p.thinFilmIOR       = src.thinFilmIOR;

    // Unify radiometric units: OpenPBR emissionLuminance is in physical nits (100 nits = 1.0 scene radiance),
    // while UsdPreviewSurface emissiveColor is already in scene radiance units -> convert to nits (* 100.0).
    p.emissionColor = src.emissionColor;
    p.emissionLuminance = (src.sourceType == UsdMaterialSourceType::UsdPreviewSurface)
                              ? (src.emissionLuminance * 100.0f)
                              : src.emissionLuminance;

    p.opacity    = src.geometryOpacity;
    p.thinWalled = src.geometryThinWalled;

    p.baseColorTex     = src.baseColorTexture;
    p.metallicTex      = src.metallicTexture;
    p.roughnessTex     = src.roughnessTexture;
    p.normalTex        = src.normalTexture;
    p.emissionTex      = src.emissionTexture;
    p.coatRoughnessTex = src.coatRoughnessTexture;
    p.transmissionTex  = src.transmissionTexture;
    p.opacityTex       = src.opacityTexture;

    p.mtlxFilePath       = src.mtlxFilePath;
    p.mtlxMaterialName   = src.mtlxMaterialName;
    p.hasProceduralGraph = src.hasProceduralGraph;

    switch (src.sourceType) {
        case UsdMaterialSourceType::MaterialXFile:
            p.sourceKind = MaterialSourceKind::MaterialXGraph;
            break;
        case UsdMaterialSourceType::UsdPreviewSurface:
            p.sourceKind = MaterialSourceKind::UsdPreviewSurface;
            break;
        default:
            p.sourceKind = src.hasProceduralGraph ? MaterialSourceKind::MaterialXGraph
                                                  : MaterialSourceKind::OpenPBR;
            break;
    }

    return p;
}

template <typename T>
bool uploadStorageBuffer(VulkanContext& context, VulkanBuffer& buf, const std::vector<T>& items) {
    const vk::DeviceSize bytes = std::max<vk::DeviceSize>(
        sizeof(T) * std::max<size_t>(items.size(), 1u), 64u);

    if (!buf.isInitialized() || buf.getSize() < bytes) {
        buf.cleanup(context);
        if (!buf.createVma(
                context,
                bytes,
                vk::BufferUsageFlagBits::eStorageBuffer |
                    vk::BufferUsageFlagBits::eTransferDst,
                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
            return false;
        }
    }

    if (items.empty()) {
        T zero{};
        return buf.uploadViaStaging(context, &zero, sizeof(T), 0);
    }
    return buf.uploadViaStaging(context, items.data(), sizeof(T) * items.size(), 0);
}

} // namespace

SceneGpuBridge::~SceneGpuBridge() = default;

bool SceneGpuBridge::initialize(VulkanContext& context, bool enableRT) {
    if (m_initialized) {
        return true;
    }

    if (!m_textureManager.initialize(context)) {
        SPDLOG_ERROR("SceneGpuBridge: Failed to initialize TextureManager");
        return false;
    }

    if (!m_mtlxCompiler.initialize()) {
        SPDLOG_WARN("SceneGpuBridge: MaterialXCompiler stdlib not found; procedural .mtlx compilation disabled");
    }

    if (!m_materialCache.initialize(context)) {
        SPDLOG_ERROR("SceneGpuBridge: Failed to initialize MaterialPipelineCache");
        cleanup(context);
        return false;
    }

    if (!m_accelStructures.initialize(context, enableRT)) {
        SPDLOG_ERROR("SceneGpuBridge: Failed to initialize AccelStructureManager");
        cleanup(context);
        return false;
    }

    if (!uploadDummyBuffers(context)) {
        SPDLOG_ERROR("SceneGpuBridge: Failed to create initial GPU scene buffers");
        cleanup(context);
        return false;
    }

    m_forceFullRebuild = true;
    m_initialized      = true;
    return true;
}

void SceneGpuBridge::cleanup(VulkanContext& context) {
    if (!m_initialized) {
        return;
    }
    if (context.isInitialized() && context.getDevice()) {
        context.waitIdle();
    }

    m_accelStructures.cleanup(context);
    destroyPrototypes(context);

    m_materialBuffer.cleanup(context);
    m_lightBuffer.cleanup(context);
    m_instanceBuffer.cleanup(context);
    m_subMeshRefBuffer.cleanup(context);

    m_materialCache.cleanup(context);
    m_textureManager.cleanup(context);

    m_drawCommands.clear();
    m_lastScenePtr          = nullptr;
    m_lastGeometryRevision  = UINT64_MAX;
    m_lastTransformRevision = UINT64_MAX;
    m_materialCount         = 0;
    m_lightCount            = 0;
    m_instanceCount         = 0;
    m_initialized           = false;
}

bool SceneGpuBridge::setRayTracingEnabled(VulkanContext& context, bool enableRT) {
    if (!m_initialized) {
        return false;
    }
    const bool wantRT = enableRT && context.supportsRayTracing() && context.supportsBufferDeviceAddress();
    if (wantRT == m_accelStructures.isRayTracingActive()) {
        return true;
    }

    context.waitIdle();
    if (!m_accelStructures.initialize(context, wantRT)) {
        return false;
    }
    m_forceFullRebuild = true;
    return true;
}

bool SceneGpuBridge::uploadDummyBuffers(VulkanContext& context) {
    OpenPBRParams defMat{};
    std::vector<GpuOpenPBRMaterial> mats = {packGpuOpenPBRMaterial(defMat)};
    std::vector<GpuLight> lights(1);
    std::vector<GpuInstanceData> insts(1);
    std::vector<GpuSubMeshRef> refs(1);

    return uploadStorageBuffer(context, m_materialBuffer, mats) &&
           uploadStorageBuffer(context, m_lightBuffer, lights) &&
           uploadStorageBuffer(context, m_instanceBuffer, insts) &&
           uploadStorageBuffer(context, m_subMeshRefBuffer, refs);
}

void SceneGpuBridge::destroyPrototypes(VulkanContext& context) {
    for (auto& proto : m_prototypes) {
        proto.vertexBuffer.cleanup(context);
        proto.indexBuffer.cleanup(context);
        proto.vertexBDA = 0;
        proto.indexBDA  = 0;
        proto.valid     = false;
    }
    m_prototypes.clear();
}

void SceneGpuBridge::updateSceneBoundsMetrics(const Scene& scene) {
    const glm::vec3 bMin   = scene.getMinBounds();
    const glm::vec3 bMax   = scene.getMaxBounds();
    const glm::vec3 rawExt = glm::max(bMax - bMin, glm::vec3(1e-4f));
    m_sceneCenter          = 0.5f * (bMin + bMax);

    const float rawSpan = std::max({rawExt.x, rawExt.y, rawExt.z});
    m_sceneExtent       = rawSpan;

    // Keep cellSize <= 0.075m for standard scenes up to ~30m (strictly < 0.10m thin-wall partition),
    // while scaling cleanly for miniature (millimeter-scale) and large (>32m) scenes.
    if (rawSpan < 0.5f) {
        m_surfaceCacheCellSize = std::max(rawSpan / 64.0f, 1e-5f);
    } else if (rawSpan <= 32.0f) {
        m_surfaceCacheCellSize = std::clamp(rawSpan / 220.0f, 0.05f, 0.075f);
    } else {
        m_surfaceCacheCellSize = rawSpan / 440.0f;
    }
}

SceneSyncFlags SceneGpuBridge::syncScene(VulkanContext& context, const Scene* scene) {
    SceneSyncFlags flags{};
    if (!m_initialized) {
        return flags;
    }

    if (!scene || !scene->isLoaded()) {
        if (m_lastScenePtr != nullptr || !m_prototypes.empty()) {
            context.waitIdle();
            m_accelStructures.destroyTLAS(context);
            m_accelStructures.destroyAllBLAS(context);
            destroyPrototypes(context);
            m_drawCommands.clear();
            m_instanceCount        = 0;
            m_lightCount           = 0;
            m_lastScenePtr         = nullptr;
            m_lastGeometryRevision = UINT64_MAX;
            m_lastTransformRevision = UINT64_MAX;
            flags.geometryRebuilt  = true;
            flags.descriptorsDirty = true;
            flags.clearSurfaceCache = true;
            flags.resetHistory     = true;
        }
        return flags;
    }

    const uint64_t geomRev = scene->getGeometryRevision();
    const uint64_t xfRev   = scene->getTransformRevision();
    const bool sceneChanged = (scene != m_lastScenePtr) || m_forceFullRebuild;
    const bool geomDirty    = sceneChanged || (geomRev != m_lastGeometryRevision);
    const bool xfDirty      = geomDirty || (xfRev != m_lastTransformRevision);

    if (!geomDirty && !xfDirty) {
        return flags;
    }

    context.waitIdle();
    updateSceneBoundsMetrics(*scene);

    if (geomDirty) {
        if (!rebuildMaterials(context, *scene)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to rebuild GPU materials");
        }
        if (!rebuildPrototypesAndBLAS(context, *scene)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to rebuild GPU prototypes/BLAS");
        }
        flags.geometryRebuilt   = true;
        flags.descriptorsDirty  = true;
        flags.clearSurfaceCache = true;
        flags.resetHistory      = true;
    }

    if (xfDirty) {
        if (!rebuildLights(context, *scene)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to rebuild GPU lights");
        }
        if (!rebuildInstancesAndTLAS(context, *scene)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to rebuild GPU instances/TLAS");
        }
        flags.transformsUpdated = true;
        flags.descriptorsDirty  = true;
    }

    m_lastScenePtr          = scene;
    m_lastGeometryRevision  = geomRev;
    m_lastTransformRevision = xfRev;
    m_forceFullRebuild      = false;
    return flags;
}

bool SceneGpuBridge::bakeProceduralMaterialX(VulkanContext& context,
                                             const std::string& mtlxPath,
                                             const std::string& mtlxMatName,
                                             OpenPBRParams& inOutParams,
                                             OpenPBRTextureSlots& inOutSlots) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (mtlxPath.empty() || !fs::exists(mtlxPath, ec) || ec) {
        return false;
    }

    try {
        mx::DocumentPtr doc = mx::createDocument();
        mx::FileSearchPath searchPath;
        fs::path p(mtlxPath);
        if (p.has_parent_path()) {
            searchPath.append(mx::FilePath(p.parent_path().string()));
        }
        if (m_mtlxCompiler.isInitialized()) {
            searchPath.append(mx::FilePath(m_mtlxCompiler.getSearchRootPath().string()));
        }
        mx::readFromXmlFile(doc, mx::FilePath(mtlxPath), searchPath);

        // Locate target material & its open_pbr_surface node
        mx::NodePtr matNode = !mtlxMatName.empty() ? doc->getNode(mtlxMatName) : nullptr;
        mx::NodePtr surfaceNode;
        if (matNode && matNode->getType() == mx::MATERIAL_TYPE_STRING) {
            if (mx::InputPtr ssInp = matNode->getInput("surfaceshader")) {
                surfaceNode = ssInp->getConnectedNode();
            }
        }
        if (!surfaceNode) {
            for (const mx::NodePtr& n : doc->getNodes()) {
                if (n->getCategory() == "open_pbr_surface") {
                    if (mtlxMatName.empty() || n->getName().find(mtlxMatName) != std::string::npos) {
                        surfaceNode = n;
                        break;
                    }
                }
            }
        }
        if (!surfaceNode) {
            return false;
        }

        auto hasGraphInput = [&](const char* inputName) -> bool {
            mx::InputPtr inp = surfaceNode->getInput(inputName);
            return inp && (inp->hasNodeName() || inp->hasNodeGraphString());
        };

        const bool bakeBaseColor = hasGraphInput("base_color");
        const bool bakeMetal     = hasGraphInput("base_metalness");
        const bool bakeRough     = hasGraphInput("specular_roughness");
        const bool bakeNormal    = hasGraphInput("geometry_normal");
        const bool bakeFuzz      = hasGraphInput("fuzz_weight");

        if (!bakeBaseColor && !bakeMetal && !bakeRough && !bakeNormal && !bakeFuzz) {
            return false;
        }

        constexpr uint32_t kBakeRes = 256u;
        const size_t texelCount = static_cast<size_t>(kBakeRes) * kBakeRes;

        std::vector<float>   baseColorPixels(bakeBaseColor ? texelCount * 4u : 0u);
        std::vector<uint8_t> metalPixels(bakeMetal ? texelCount * 4u : 0u);
        std::vector<uint8_t> roughPixels(bakeRough ? texelCount * 4u : 0u);
        std::vector<uint8_t> normalPixels(bakeNormal ? texelCount * 4u : 0u);

        double fuzzAccum = 0.0;

        for (uint32_t y = 0; y < kBakeRes; ++y) {
            const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(kBakeRes);
            for (uint32_t x = 0; x < kBakeRes; ++x) {
                const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(kBakeRes);
                const size_t idx = (static_cast<size_t>(y) * kBakeRes + x) * 4u;

                // Map UV cleanly to seamless 3D object coordinates on a sphere/box surface
                const float theta = u * glm::two_pi<float>();
                const float phi   = v * glm::pi<float>();
                MtlxEvalContext evalCtx{};
                evalCtx.uv = glm::vec2(u, v);
                evalCtx.objPos = glm::vec3(
                    std::sin(phi) * std::cos(theta),
                    std::cos(phi),
                    std::sin(phi) * std::sin(theta)) * 0.45f;

                if (bakeBaseColor) {
                    auto c = evalMtlxInput(surfaceNode, "base_color",
                                           MtlxEvalValue{glm::vec4(inOutParams.baseColor, 1.0f), 3},
                                           evalCtx, 0);
                    baseColorPixels[idx + 0] = std::max(c.v.r, 0.0f);
                    baseColorPixels[idx + 1] = std::max(c.v.g, 0.0f);
                    baseColorPixels[idx + 2] = std::max(c.v.b, 0.0f);
                    baseColorPixels[idx + 3] = 1.0f;
                }
                if (bakeMetal) {
                    auto m = evalMtlxInput(surfaceNode, "base_metalness",
                                           MtlxEvalValue{glm::vec4(inOutParams.baseMetalness), 1},
                                           evalCtx, 0);
                    const uint8_t b = static_cast<uint8_t>(std::clamp(m.v.x, 0.0f, 1.0f) * 255.0f + 0.5f);
                    metalPixels[idx + 0] = b;
                    metalPixels[idx + 1] = b;
                    metalPixels[idx + 2] = b;
                    metalPixels[idx + 3] = 255u;
                }
                if (bakeRough) {
                    auto r = evalMtlxInput(surfaceNode, "specular_roughness",
                                           MtlxEvalValue{glm::vec4(inOutParams.specularRoughness), 1},
                                           evalCtx, 0);
                    const uint8_t b = static_cast<uint8_t>(std::clamp(r.v.x, 0.0f, 1.0f) * 255.0f + 0.5f);
                    roughPixels[idx + 0] = b;
                    roughPixels[idx + 1] = b;
                    roughPixels[idx + 2] = b;
                    roughPixels[idx + 3] = 255u;
                }
                if (bakeNormal) {
                    auto n = evalMtlxInput(surfaceNode, "geometry_normal",
                                           MtlxEvalValue{glm::vec4(0.5f, 0.5f, 1.0f, 1.0f), 3},
                                           evalCtx, 0);
                    normalPixels[idx + 0] = static_cast<uint8_t>(std::clamp(n.v.x, 0.0f, 1.0f) * 255.0f + 0.5f);
                    normalPixels[idx + 1] = static_cast<uint8_t>(std::clamp(n.v.y, 0.0f, 1.0f) * 255.0f + 0.5f);
                    normalPixels[idx + 2] = static_cast<uint8_t>(std::clamp(n.v.z, 0.0f, 1.0f) * 255.0f + 0.5f);
                    normalPixels[idx + 3] = 255u;
                }
                if (bakeFuzz) {
                    auto fz = evalMtlxInput(surfaceNode, "fuzz_weight",
                                            MtlxEvalValue{glm::vec4(inOutParams.fuzzWeight), 1},
                                            evalCtx, 0);
                    fuzzAccum += std::clamp(fz.v.x, 0.0f, 1.0f);
                }
            }
        }

        if (bakeBaseColor) {
            TextureCreateParams tp{};
            tp.colorSpace      = TextureColorSpace::Linear;
            tp.generateMipmaps = true;
            tp.debugName       = "mtlx_bake_albedo_" + mtlxMatName;
            const uint32_t slot = m_textureManager.createTextureRGBAFloat(
                context, kBakeRes, kBakeRes, baseColorPixels.data(), tp);
            if (slot != TextureManager::kInvalidSlot && slot < kMaxBindlessTextures) {
                inOutSlots.baseColorTex = static_cast<int32_t>(slot);
                // Set baseColor multiplier to white so baked linear albedo is used directly
                inOutParams.baseColor = glm::vec3(1.0f);
            }
        }
        if (bakeMetal) {
            TextureCreateParams tp{};
            tp.colorSpace      = TextureColorSpace::Linear;
            tp.generateMipmaps = true;
            tp.debugName       = "mtlx_bake_metal_" + mtlxMatName;
            const uint32_t slot = m_textureManager.createTextureRGBA8(
                context, kBakeRes, kBakeRes, metalPixels.data(), tp);
            if (slot != TextureManager::kInvalidSlot && slot < kMaxBindlessTextures) {
                inOutSlots.metallicTex = static_cast<int32_t>(slot);
                inOutParams.baseMetalness = 1.0f;
            }
        }
        if (bakeRough) {
            TextureCreateParams tp{};
            tp.colorSpace      = TextureColorSpace::Linear;
            tp.generateMipmaps = true;
            tp.debugName       = "mtlx_bake_rough_" + mtlxMatName;
            const uint32_t slot = m_textureManager.createTextureRGBA8(
                context, kBakeRes, kBakeRes, roughPixels.data(), tp);
            if (slot != TextureManager::kInvalidSlot && slot < kMaxBindlessTextures) {
                inOutSlots.roughnessTex = static_cast<int32_t>(slot);
                inOutParams.specularRoughness = 1.0f;
            }
        }
        if (bakeNormal) {
            TextureCreateParams tp{};
            tp.colorSpace      = TextureColorSpace::Linear;
            tp.generateMipmaps = true;
            tp.debugName       = "mtlx_bake_normal_" + mtlxMatName;
            const uint32_t slot = m_textureManager.createTextureRGBA8(
                context, kBakeRes, kBakeRes, normalPixels.data(), tp);
            if (slot != TextureManager::kInvalidSlot && slot < kMaxBindlessTextures) {
                inOutSlots.normalTex = static_cast<int32_t>(slot);
            }
        }
        if (bakeFuzz && texelCount > 0) {
            inOutParams.fuzzWeight = static_cast<float>(fuzzAccum / static_cast<double>(texelCount));
        }

        SPDLOG_INFO("SceneGpuBridge: Baked MaterialX procedural graph '{}' ({}x{}, albedo={}, metal={}, rough={}, normal={})",
                    mtlxMatName, kBakeRes, kBakeRes,
                    inOutSlots.baseColorTex, inOutSlots.metallicTex,
                    inOutSlots.roughnessTex, inOutSlots.normalTex);
        return true;
    } catch (const std::exception& e) {
        SPDLOG_WARN("SceneGpuBridge: Failed to bake MaterialX graph '{}' from '{}': {}",
                    mtlxMatName, mtlxPath, e.what());
        return false;
    }
}

bool SceneGpuBridge::rebuildMaterials(VulkanContext& context, const Scene& scene) {
    const auto& usdMaterials = scene.getMaterials();
    std::vector<GpuOpenPBRMaterial> gpuMaterials;
    gpuMaterials.reserve(usdMaterials.size() + 1u);

    m_proceduralMaterialCount = 0;

    auto loadTexSlot = [&](const std::string& path, TextureColorSpace cs) -> int32_t {
        if (path.empty()) {
            return kUnboundTextureSlot;
        }
        TextureCreateParams tp{};
        tp.colorSpace      = cs;
        tp.generateMipmaps = true;
        tp.flipVertically  = true; // OpenUSD UsdUVTexture uses bottom-left (0,0) UV origin
        uint32_t slot = TextureManager::kInvalidSlot;
        if (const auto* mem = scene.findEmbeddedAsset(path)) {
            slot = m_textureManager.loadTextureFromMemory(
                context, path, mem->data(), mem->size(), tp);
        } else {
            slot = m_textureManager.loadTexture(context, path, tp);
        }
        if (slot == TextureManager::kInvalidSlot || slot >= kMaxBindlessTextures) {
            return kUnboundTextureSlot;
        }
        return static_cast<int32_t>(slot);
    };

    for (size_t i = 0; i < usdMaterials.size(); ++i) {
        const UsdMaterialData& usdMat = usdMaterials[i];
        OpenPBRParams params = convertUsdMaterialToOpenPBR(usdMat);
        OpenPBRTextureSlots slots{};
        uint32_t shaderPipelineId = 0u;

        // If external MaterialX document is referenced, compile through MaterialXCompiler + MaterialPipelineCache
        // and extract authoritative OpenPBR constants + bake procedural nodegraphs!
        if (!usdMat.mtlxFilePath.empty() && m_mtlxCompiler.isInitialized()) {
            const std::string matName = !usdMat.mtlxMaterialName.empty()
                                            ? usdMat.mtlxMaterialName
                                            : usdMat.name;
            OpenPBRParams mtlxParams{};
            if (m_mtlxCompiler.extractOpenPBRParams(usdMat.mtlxFilePath, matName, mtlxParams)) {
                params = mtlxParams;
                params.mtlxFilePath     = usdMat.mtlxFilePath;
                params.mtlxMaterialName = matName;
                if (usdMat.hasProceduralGraph) {
                    params.hasProceduralGraph = true;
                }
            }

            if (const CachedMaterialShaders* cached = m_materialCache.getOrCompileFromFile(
                    context, m_mtlxCompiler, usdMat.mtlxFilePath, matName)) {
                shaderPipelineId = static_cast<uint32_t>(cached->contentHash & 0xFFFFFFFFu);
            }

            if (params.hasProceduralGraph || usdMat.hasProceduralGraph) {
                if (bakeProceduralMaterialX(context, usdMat.mtlxFilePath, matName, params, slots)) {
                    ++m_proceduralMaterialCount;
                    params.hasProceduralGraph = true;
                    params.sourceKind         = MaterialSourceKind::MaterialXGraph;
                }
            }
        }

        // Load any file-backed texture channels not already populated by procedural baking
        if (slots.baseColorTex == kUnboundTextureSlot && !params.baseColorTex.empty()) {
            slots.baseColorTex = loadTexSlot(params.baseColorTex, TextureColorSpace::SRGB);
        }
        if (slots.metallicTex == kUnboundTextureSlot && !params.metallicTex.empty()) {
            slots.metallicTex = loadTexSlot(params.metallicTex, TextureColorSpace::Linear);
        }
        if (slots.roughnessTex == kUnboundTextureSlot && !params.roughnessTex.empty()) {
            slots.roughnessTex = loadTexSlot(params.roughnessTex, TextureColorSpace::Linear);
        }
        if (slots.normalTex == kUnboundTextureSlot && !params.normalTex.empty()) {
            slots.normalTex = loadTexSlot(params.normalTex, TextureColorSpace::Linear);
        }
        if (slots.emissionTex == kUnboundTextureSlot && !params.emissionTex.empty()) {
            slots.emissionTex = loadTexSlot(params.emissionTex, TextureColorSpace::SRGB);
        }
        if (slots.coatRoughnessTex == kUnboundTextureSlot && !params.coatRoughnessTex.empty()) {
            slots.coatRoughnessTex = loadTexSlot(params.coatRoughnessTex, TextureColorSpace::Linear);
        }
        if (slots.transmissionTex == kUnboundTextureSlot && !params.transmissionTex.empty()) {
            slots.transmissionTex = loadTexSlot(params.transmissionTex, TextureColorSpace::Linear);
        }
        if (slots.opacityTex == kUnboundTextureSlot && !params.opacityTex.empty()) {
            slots.opacityTex = loadTexSlot(params.opacityTex, TextureColorSpace::Linear);
        }

        gpuMaterials.push_back(packGpuOpenPBRMaterial(
            params, slots, shaderPipelineId, static_cast<uint32_t>(i)));
    }

    // Append default fallback material at the end for meshes with materialIndex == -1
    m_defaultMaterialIndex = static_cast<uint32_t>(gpuMaterials.size());
    OpenPBRParams fallbackMat{};
    fallbackMat.baseColor         = glm::vec3(0.72f, 0.72f, 0.74f);
    fallbackMat.specularRoughness = 0.45f;
    gpuMaterials.push_back(packGpuOpenPBRMaterial(fallbackMat, {}, 0u, m_defaultMaterialIndex));

    m_materialCount = static_cast<uint32_t>(gpuMaterials.size());
    return uploadStorageBuffer(context, m_materialBuffer, gpuMaterials);
}

bool SceneGpuBridge::rebuildLights(VulkanContext& context, const Scene& scene) {
    const auto& sceneLights = scene.getLights();
    std::vector<GpuLight> gpuLights;
    gpuLights.reserve(sceneLights.size() + 2u);
    m_domeEnvTexSlot = -1;

    for (const auto& light : sceneLights) {
        GpuLight gl{};
        const uint32_t typeIdx = static_cast<uint32_t>(light.type);
        gl.positionType       = glm::vec4(light.position, static_cast<float>(typeIdx));
        gl.directionIntensity = glm::vec4(glm::normalize(light.direction), light.getEffectiveIntensity());

        float param = 0.0f;
        float area  = 1.0f;
        if (light.type == LightType::Distant) {
            param = glm::radians(std::max(light.angle, 0.05f));
            area  = 1.0f;
        } else if (light.type == LightType::Rect) {
            param = 0.0f;
            area  = std::max(light.width * light.height, 1e-4f);
        } else if (light.type == LightType::Sphere) {
            param = std::max(light.radius, 1e-3f);
            area  = 4.0f * glm::pi<float>() * param * param;
        } else if (light.type == LightType::Disk) {
            param = std::max(light.radius, 1e-3f);
            area  = glm::pi<float>() * param * param;
        } else if (light.type == LightType::Dome) {
            param = 0.0f;
            area  = 1.0f;
        }

        int32_t envSlot = -1;
        if (!light.texturePath.empty()) {
            uint32_t loadedSlot = TextureManager::kInvalidSlot;
            if (const auto* mem = scene.findEmbeddedAsset(light.texturePath)) {
                TextureCreateParams tp{};
                tp.colorSpace      = (light.type == LightType::Dome) ? TextureColorSpace::Linear : TextureColorSpace::SRGB;
                tp.generateMipmaps = true;
                tp.clampToEdgeV    = (light.type == LightType::Dome);
                tp.flipVertically  = (light.type != LightType::Dome);
                tp.addressModeU    = vk::SamplerAddressMode::eRepeat;
                tp.addressModeV    = (light.type == LightType::Dome)
                                         ? vk::SamplerAddressMode::eClampToEdge
                                         : vk::SamplerAddressMode::eRepeat;
                loadedSlot = m_textureManager.loadTextureFromMemory(
                    context, light.texturePath, mem->data(), mem->size(), tp);
            } else {
                loadedSlot = (light.type == LightType::Dome)
                                 ? m_textureManager.loadEnvironmentHDR(context, light.texturePath)
                                 : m_textureManager.loadTexture(context, light.texturePath);
            }
            if (loadedSlot != TextureManager::kInvalidSlot && loadedSlot < kMaxBindlessTextures) {
                envSlot = static_cast<int32_t>(loadedSlot);
                if (light.type == LightType::Dome) {
                    m_domeEnvTexSlot = envSlot;
                }
            }
        }

        gl.colorParam     = glm::vec4(glm::max(light.color, glm::vec3(0.0f)), param);
        gl.tangentUWidth  = glm::vec4(light.tangentU, std::max(light.width, 1e-3f));
        gl.tangentVHeight = glm::vec4(light.tangentV, std::max(light.height, 1e-3f));
        gl.extra          = glm::vec4(light.normalize ? 1.0f : 0.0f,
                                      static_cast<float>(envSlot),
                                      area,
                                      0.0f);
        gpuLights.push_back(gl);
    }

    // Only inject default studio lighting when a bare USD asset has neither UsdLux lights nor emissive meshes
    if (gpuLights.empty()) {
        bool hasEmissive = false;
        for (const auto& m : scene.getMaterials()) {
            if (m.isEmissive()) {
                hasEmissive = true;
                break;
            }
        }
        if (!hasEmissive) {
            GpuLight key{};
            key.positionType       = glm::vec4(0.0f, 0.0f, 0.0f, 0.0f); // Distant
            key.directionIntensity = glm::vec4(glm::normalize(glm::vec3(-0.6f, -0.8f, -0.5f)), 3.0f);
            key.colorParam         = glm::vec4(1.0f, 0.97f, 0.92f, glm::radians(1.0f));
            key.extra              = glm::vec4(0.0f, -1.0f, 1.0f, 0.0f);
            gpuLights.push_back(key);

            GpuLight dome{};
            dome.positionType       = glm::vec4(0.0f, 0.0f, 0.0f, 4.0f); // Dome
            dome.directionIntensity = glm::vec4(0.0f, -1.0f, 0.0f, 0.45f);
            dome.colorParam         = glm::vec4(0.45f, 0.52f, 0.62f, 0.0f);
            dome.extra              = glm::vec4(0.0f, -1.0f, 1.0f, 0.0f);
            gpuLights.push_back(dome);
        }
    }

    m_lightCount = static_cast<uint32_t>(gpuLights.size());
    return uploadStorageBuffer(context, m_lightBuffer, gpuLights);
}

bool SceneGpuBridge::rebuildPrototypesAndBLAS(VulkanContext& context, const Scene& scene) {
    destroyPrototypes(context);

    const auto& sceneProtos = scene.getPrototypes();
    if (sceneProtos.empty()) {
        m_accelStructures.destroyAllBLAS(context);
        return true;
    }

    const bool useRT  = m_accelStructures.isRayTracingActive();
    const bool useBDA = context.supportsBufferDeviceAddress();

    vk::BufferUsageFlags vtxUsage =
        vk::BufferUsageFlagBits::eVertexBuffer |
        vk::BufferUsageFlagBits::eStorageBuffer |
        vk::BufferUsageFlagBits::eTransferDst;
    vk::BufferUsageFlags idxUsage =
        vk::BufferUsageFlagBits::eIndexBuffer |
        vk::BufferUsageFlagBits::eStorageBuffer |
        vk::BufferUsageFlagBits::eTransferDst;
    if (useBDA) {
        vtxUsage |= vk::BufferUsageFlagBits::eShaderDeviceAddress;
        idxUsage |= vk::BufferUsageFlagBits::eShaderDeviceAddress;
    }
    if (useRT) {
        vtxUsage |= vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR;
        idxUsage |= vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR;
    }

    m_prototypes.resize(sceneProtos.size());
    std::vector<std::vector<BlasSubMeshBuildInput>> blasInputs(sceneProtos.size());

    for (size_t p = 0; p < sceneProtos.size(); ++p) {
        const Mesh& mesh = sceneProtos[p];
        const auto& verts   = mesh.getVertices();
        const auto& indices = mesh.getIndices();
        if (verts.empty() || indices.size() < 3u) {
            continue;
        }

        const auto& normals  = mesh.getNormals();
        const auto& tangents = mesh.getTangents();
        const auto& uvs      = mesh.getUVs();
        const auto& colors   = mesh.getColors();

        std::vector<GpuVertex> gpuVerts(verts.size());
        for (size_t v = 0; v < verts.size(); ++v) {
            const glm::vec3 pos = verts[v];
            const glm::vec3 nrm = (v < normals.size()) ? normals[v] : glm::vec3(0.0f, 1.0f, 0.0f);
            const glm::vec4 tan = (v < tangents.size()) ? tangents[v] : glm::vec4(1.0f, 0.0f, 0.0f, 1.0f);
            const glm::vec2 uv  = (v < uvs.size()) ? uvs[v] : glm::vec2(0.0f, 0.0f);
            const glm::vec3 col = (v < colors.size()) ? colors[v] : glm::vec3(1.0f, 1.0f, 1.0f);

            gpuVerts[v].posU     = glm::vec4(pos, uv.x);
            gpuVerts[v].normalV  = glm::vec4(nrm, uv.y);
            gpuVerts[v].tangent  = tan;
            gpuVerts[v].colorPad = glm::vec4(col, 1.0f);
        }

        auto& gp = m_prototypes[p];
        const vk::DeviceSize vBytes = sizeof(GpuVertex) * gpuVerts.size();
        const vk::DeviceSize iBytes = sizeof(uint32_t) * indices.size();

        if (!gp.vertexBuffer.createVma(context, vBytes, vtxUsage, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE) ||
            !gp.vertexBuffer.uploadViaStaging(context, gpuVerts.data(), vBytes, 0)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to upload vertex buffer for prototype {}", p);
            return false;
        }
        if (!gp.indexBuffer.createVma(context, iBytes, idxUsage, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE) ||
            !gp.indexBuffer.uploadViaStaging(context, indices.data(), iBytes, 0)) {
            SPDLOG_ERROR("SceneGpuBridge: Failed to upload index buffer for prototype {}", p);
            return false;
        }

        gp.vertexCount = static_cast<uint32_t>(gpuVerts.size());
        gp.indexCount  = static_cast<uint32_t>(indices.size());
        gp.vertexBDA   = useBDA ? gp.vertexBuffer.getDeviceAddress(context) : 0;
        gp.indexBDA    = useBDA ? gp.indexBuffer.getDeviceAddress(context) : 0;
        gp.subMeshes   = mesh.getSubMeshes();
        if (gp.subMeshes.empty()) {
            SubMesh whole{};
            whole.indexOffset   = 0;
            whole.indexCount    = gp.indexCount;
            whole.materialIndex = mesh.getMaterialIndex();
            whole.name          = "default";
            gp.subMeshes.push_back(whole);
        }
        gp.valid = true;

        if (useRT) {
            blasInputs[p].reserve(gp.subMeshes.size());
            for (const auto& sm : gp.subMeshes) {
                BlasSubMeshBuildInput bi{};
                bi.vertexBufferAddress = gp.vertexBDA;
                bi.indexBufferAddress  = gp.indexBDA;
                bi.vertexCount         = gp.vertexCount;
                bi.vertexStride        = sizeof(GpuVertex);
                bi.indexOffset         = sm.indexOffset;
                bi.indexCount          = sm.indexCount;
                bi.opaque              = true;
                blasInputs[p].push_back(bi);
            }
        }
    }

    if (useRT) {
        return m_accelStructures.buildAllBLAS(context, blasInputs);
    }
    return true;
}

bool SceneGpuBridge::rebuildInstancesAndTLAS(VulkanContext& context, const Scene& scene) {
    const auto& instances = scene.getInstances();
    const auto& meshes    = scene.getMeshes();

    std::vector<GpuInstanceData> gpuInstances;
    std::vector<GpuSubMeshRef>   gpuSubMeshRefs;
    std::vector<TlasInstanceInput> tlasInputs;
    m_drawCommands.clear();

    gpuInstances.reserve(instances.size());
    tlasInputs.reserve(instances.size());

    auto resolveMatIndex = [&](int32_t idx) -> uint32_t {
        if (idx >= 0 && static_cast<uint32_t>(idx) < m_defaultMaterialIndex) {
            return static_cast<uint32_t>(idx);
        }
        return m_defaultMaterialIndex;
    };

    for (size_t i = 0; i < instances.size(); ++i) {
        const SceneInstance& inst = instances[i];
        if (inst.prototypeId < 0 || static_cast<size_t>(inst.prototypeId) >= m_prototypes.size()) {
            continue;
        }
        const GpuPrototypeMesh& proto = m_prototypes[static_cast<size_t>(inst.prototypeId)];
        if (!proto.valid || proto.subMeshes.empty()) {
            continue;
        }

        const uint32_t gpuInstId = static_cast<uint32_t>(gpuInstances.size());
        const uint32_t submeshOffset = static_cast<uint32_t>(gpuSubMeshRefs.size());

        // Prefer per-instance submesh overrides from MeshData if available (matches prototype submesh count)
        const std::vector<SubMesh>* instSubMeshes = nullptr;
        if (inst.meshIndex < meshes.size() && !meshes[inst.meshIndex].subMeshes.empty() &&
            meshes[inst.meshIndex].subMeshes.size() == proto.subMeshes.size()) {
            instSubMeshes = &meshes[inst.meshIndex].subMeshes;
        }

        uint32_t emittedSubMeshes = 0;
        for (size_t s = 0; s < proto.subMeshes.size(); ++s) {
            const SubMesh& pSm = proto.subMeshes[s];
            if (pSm.indexCount < 3u) {
                continue;
            }
            int32_t rawMat = pSm.materialIndex;
            if (instSubMeshes && (*instSubMeshes)[s].materialIndex >= 0) {
                rawMat = (*instSubMeshes)[s].materialIndex;
            } else if (rawMat < 0 && inst.materialIndex >= 0) {
                rawMat = inst.materialIndex;
            }
            const uint32_t matIdx = resolveMatIndex(rawMat);

            GpuSubMeshRef ref{};
            ref.vertexBDA     = proto.vertexBDA;
            ref.indexBDA      = proto.indexBDA;
            ref.indexOffset   = pSm.indexOffset;
            ref.indexCount    = pSm.indexCount;
            ref.materialIndex = matIdx;
            ref.flags         = inst.isEmissive ? 1u : 0u;
            gpuSubMeshRefs.push_back(ref);

            DrawSubMeshCommand cmd{};
            cmd.prototypeId   = static_cast<uint32_t>(inst.prototypeId);
            cmd.instanceId    = gpuInstId;
            cmd.indexOffset   = pSm.indexOffset;
            cmd.indexCount    = pSm.indexCount;
            cmd.materialIndex = matIdx;
            m_drawCommands.push_back(cmd);

            ++emittedSubMeshes;
        }

        if (emittedSubMeshes == 0) {
            continue;
        }

        GpuInstanceData gi{};
        gi.model     = inst.transform;
        gi.prevModel = inst.prevTransform;
        gi.meta      = glm::uvec4(
            static_cast<uint32_t>(inst.prototypeId),
            submeshOffset,
            emittedSubMeshes,
            inst.isEmissive ? 1u : 0u);
        gpuInstances.push_back(gi);

        TlasInstanceInput ti{};
        ti.transform           = inst.transform;
        ti.instanceCustomIndex = gpuInstId;
        ti.blasIndex           = static_cast<uint32_t>(inst.prototypeId);
        ti.mask                = 0xFFu;
        tlasInputs.push_back(ti);
    }

    m_instanceCount = static_cast<uint32_t>(gpuInstances.size());

    if (!uploadStorageBuffer(context, m_instanceBuffer, gpuInstances) ||
        !uploadStorageBuffer(context, m_subMeshRefBuffer, gpuSubMeshRefs)) {
        return false;
    }

    if (m_accelStructures.isRayTracingActive()) {
        return m_accelStructures.buildTLAS(context, tlasInputs);
    }
    return true;
}

} // namespace usd_vk
