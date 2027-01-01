#include "render/gi/light_sampling.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

namespace usd_vk {

namespace {

inline float linearLuminance(const glm::vec3& c) noexcept {
    return 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b;
}

inline float sanitizeNonNeg(float v) noexcept {
    return (std::isfinite(v) && v > 0.0f) ? v : 0.0f;
}

EnvCdfBuildResult finalizeEnvCdfFromWeights(const std::vector<double>& cellWeights, uint32_t w, uint32_t h,
                                            int32_t domeLightIndex) {
    EnvCdfBuildResult res{};
    if (w == 0u || h == 0u || cellWeights.size() != static_cast<size_t>(w) * static_cast<size_t>(h)) {
        return res;
    }

    res.marginalCdf.assign(h, 0.0f);
    res.condCdf.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0.0f);
    res.pdfTable.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0.0f);

    std::vector<double> rowSums(h, 0.0);
    double totalSum = 0.0;
    for (uint32_t y = 0u; y < h; ++y) {
        double rSum = 0.0;
        const size_t rowBase = static_cast<size_t>(y) * static_cast<size_t>(w);
        for (uint32_t x = 0u; x < w; ++x) {
            rSum += std::max(cellWeights[rowBase + x], 0.0);
        }
        rowSums[y] = rSum;
        totalSum += rSum;
    }

    // Fallback to uniform sin(theta) distribution if entire environment is black
    if (totalSum <= 1e-12) {
        constexpr double kPi = std::numbers::pi_v<double>;
        totalSum = 0.0;
        std::vector<double> uniformWeights(static_cast<size_t>(w) * static_cast<size_t>(h), 0.0);
        for (uint32_t y = 0u; y < h; ++y) {
            const double theta = kPi * (static_cast<double>(y) + 0.5) / static_cast<double>(h);
            const double sinT = std::max(std::sin(theta), 1e-6);
            double rSum = 0.0;
            const size_t rowBase = static_cast<size_t>(y) * static_cast<size_t>(w);
            for (uint32_t x = 0u; x < w; ++x) {
                uniformWeights[rowBase + x] = sinT;
                rSum += sinT;
            }
            rowSums[y] = rSum;
            totalSum += rSum;
        }
        return finalizeEnvCdfFromWeights(uniformWeights, w, h, domeLightIndex);
    }

    const double invTotal = 1.0 / totalSum;
    const double uvScale = static_cast<double>(w) * static_cast<double>(h);
    double runningRow = 0.0;

    for (uint32_t y = 0u; y < h; ++y) {
        runningRow += rowSums[y];
        res.marginalCdf[y] = (y + 1u == h) ? 1.0f : static_cast<float>(std::clamp(runningRow * invTotal, 0.0, 1.0));

        const size_t rowBase = static_cast<size_t>(y) * static_cast<size_t>(w);
        const double rSum = rowSums[y];
        if (rSum > 1e-15) {
            const double invRow = 1.0 / rSum;
            double runningCol = 0.0;
            for (uint32_t x = 0u; x < w; ++x) {
                const double cw = std::max(cellWeights[rowBase + x], 0.0);
                runningCol += cw;
                res.condCdf[rowBase + x] =
                    (x + 1u == w) ? 1.0f : static_cast<float>(std::clamp(runningCol * invRow, 0.0, 1.0));
                // Normalized continuous UV density p(u, v) integrating to 1 over [0, 1]^2
                res.pdfTable[rowBase + x] = static_cast<float>((cw * invTotal) * uvScale);
            }
        } else {
            for (uint32_t x = 0u; x < w; ++x) {
                res.condCdf[rowBase + x] = static_cast<float>(x + 1u) / static_cast<float>(w);
                res.pdfTable[rowBase + x] = 0.0f;
            }
        }
    }

    res.header.width = w;
    res.header.height = h;
    res.header.totalWeight = static_cast<float>(totalSum / uvScale);
    res.header.domeLightIndex = domeLightIndex;
    res.valid = true;
    return res;
}

} // namespace

EnvCdfBuildResult buildEnvCdfFromRgba32f(const float* rgbaPixels, uint32_t srcWidth, uint32_t srcHeight,
                                         uint32_t maxWidth, uint32_t maxHeight, int32_t domeLightIndex,
                                         const glm::vec3& colorTint, float intensity) {
    if (!rgbaPixels || srcWidth == 0u || srcHeight == 0u) {
        return {};
    }

    const uint32_t dstW = std::clamp(srcWidth, 1u, std::max(maxWidth, 1u));
    const uint32_t dstH = std::clamp(srcHeight, 1u, std::max(maxHeight, 1u));

    std::vector<double> weights(static_cast<size_t>(dstW) * static_cast<size_t>(dstH), 0.0);
    constexpr double kPi = std::numbers::pi_v<double>;
    const glm::vec3 safeTint = glm::max(colorTint, glm::vec3(0.0f)) * sanitizeNonNeg(intensity);

    for (uint32_t y = 0u; y < dstH; ++y) {
        const uint32_t sy0 = (y * srcHeight) / dstH;
        const uint32_t sy1 = std::max(sy0 + 1u, ((y + 1u) * srcHeight) / dstH);
        const double theta = kPi * (static_cast<double>(y) + 0.5) / static_cast<double>(dstH);
        const double sinTheta = std::max(std::sin(theta), 1e-6);

        for (uint32_t x = 0u; x < dstW; ++x) {
            const uint32_t sx0 = (x * srcWidth) / dstW;
            const uint32_t sx1 = std::max(sx0 + 1u, ((x + 1u) * srcWidth) / dstW);

            double lumSum = 0.0;
            uint32_t count = 0u;
            for (uint32_t sy = sy0; sy < sy1 && sy < srcHeight; ++sy) {
                for (uint32_t sx = sx0; sx < sx1 && sx < srcWidth; ++sx) {
                    const size_t idx = (static_cast<size_t>(sy) * static_cast<size_t>(srcWidth) + sx) * 4u;
                    const glm::vec3 c(sanitizeNonNeg(rgbaPixels[idx + 0u]), sanitizeNonNeg(rgbaPixels[idx + 1u]),
                                      sanitizeNonNeg(rgbaPixels[idx + 2u]));
                    lumSum += static_cast<double>(linearLuminance(c * safeTint));
                    ++count;
                }
            }
            const double meanLum = (count > 0u) ? (lumSum / static_cast<double>(count)) : 0.0;
            weights[static_cast<size_t>(y) * static_cast<size_t>(dstW) + x] = meanLum * sinTheta;
        }
    }

    return finalizeEnvCdfFromWeights(weights, dstW, dstH, domeLightIndex);
}

EnvCdfBuildResult buildStudioDomeCdf(const glm::vec3& domeColor, float domeIntensity, int32_t domeLightIndex,
                                     uint32_t width, uint32_t height) {
    const uint32_t w = std::max(width, 4u);
    const uint32_t h = std::max(height, 4u);
    std::vector<double> weights(static_cast<size_t>(w) * static_cast<size_t>(h), 0.0);

    constexpr double kPi = std::numbers::pi_v<double>;
    constexpr double kTwoPi = 2.0 * kPi;
    const glm::vec3 softboxDir = glm::normalize(glm::vec3(0.45f, 0.78f, 0.42f));
    const glm::vec3 rimDir = glm::normalize(glm::vec3(-0.65f, 0.45f, -0.55f));
    const float baseLum = linearLuminance(glm::max(domeColor, glm::vec3(0.0f))) * sanitizeNonNeg(domeIntensity);

    auto smoothstep = [](float edge0, float edge1, float x) {
        const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    };

    for (uint32_t y = 0u; y < h; ++y) {
        const double v = (static_cast<double>(y) + 0.5) / static_cast<double>(h);
        const double theta = kPi * v;
        const double sinT = std::max(std::sin(theta), 1e-6);
        const double cosT = std::cos(theta);

        for (uint32_t x = 0u; x < w; ++x) {
            const double u = (static_cast<double>(x) + 0.5) / static_cast<double>(w);
            const double phi = (u - 0.5) * kTwoPi;
            const glm::vec3 dir(static_cast<float>(sinT * std::cos(phi)), static_cast<float>(cosT),
                                static_cast<float>(sinT * std::sin(phi)));
            const float upMask = smoothstep(-0.35f, 0.85f, dir.y);
            const float grad = glm::mix(0.45f, 1.25f, upMask);
            const float softbox = std::pow(std::max(glm::dot(dir, softboxDir), 0.0f), 12.0f) * 0.9f;
            const float rimBox = std::pow(std::max(glm::dot(dir, rimDir), 0.0f), 10.0f) * 0.45f;
            const double radLum = static_cast<double>(baseLum * (grad + softbox + rimBox));
            weights[static_cast<size_t>(y) * static_cast<size_t>(w) + x] = radLum * sinT;
        }
    }

    return finalizeEnvCdfFromWeights(weights, w, h, domeLightIndex);
}

bool buildEmissiveAliasTable(const std::vector<GpuEmissiveTri>& tris, std::vector<GpuAliasEntry>& outAlias,
                             float& outTotalPower) {
    outAlias.clear();
    outTotalPower = 0.0f;
    if (tris.empty()) {
        return true;
    }

    const size_t n = tris.size();
    std::vector<double> powers(n, 0.0);
    double totalPower = 0.0;
    constexpr double kPi = std::numbers::pi_v<double>;

    for (size_t i = 0; i < n; ++i) {
        const double area = static_cast<double>(sanitizeNonNeg(tris[i].v0Area.w));
        const glm::vec3 rad(sanitizeNonNeg(tris[i].radiancePrim.r), sanitizeNonNeg(tris[i].radiancePrim.g),
                            sanitizeNonNeg(tris[i].radiancePrim.b));
        const double lum = static_cast<double>(linearLuminance(rad));
        const double p = area * kPi * lum;
        powers[i] = p;
        totalPower += p;
    }

    if (totalPower <= 1e-12) {
        return true;
    }

    outTotalPower = static_cast<float>(totalPower);
    outAlias.resize(n);

    std::vector<double> scaled(n, 0.0);
    std::vector<uint32_t> smallWork;
    std::vector<uint32_t> largeWork;
    smallWork.reserve(n);
    largeWork.reserve(n);

    const double invTotal = 1.0 / totalPower;
    for (size_t i = 0; i < n; ++i) {
        const double selProb = powers[i] * invTotal;
        const double area = std::max(static_cast<double>(tris[i].v0Area.w), 1e-12);
        outAlias[i].selectionProb = static_cast<float>(selProb);
        outAlias[i].pdfArea = static_cast<float>(selProb / area);
        outAlias[i].alias = static_cast<uint32_t>(i);
        outAlias[i].prob = 1.0f;

        scaled[i] = selProb * static_cast<double>(n);
        if (scaled[i] < 1.0) {
            smallWork.push_back(static_cast<uint32_t>(i));
        } else {
            largeWork.push_back(static_cast<uint32_t>(i));
        }
    }

    // Vose's O(N) Alias Table construction
    while (!smallWork.empty() && !largeWork.empty()) {
        const uint32_t l = smallWork.back();
        smallWork.pop_back();
        const uint32_t g = largeWork.back();
        largeWork.pop_back();

        outAlias[l].prob = static_cast<float>(std::clamp(scaled[l], 0.0, 1.0));
        outAlias[l].alias = g;

        scaled[g] = (scaled[g] + scaled[l]) - 1.0;
        if (scaled[g] < 1.0) {
            smallWork.push_back(g);
        } else {
            largeWork.push_back(g);
        }
    }

    for (uint32_t g : largeWork) {
        outAlias[g].prob = 1.0f;
        outAlias[g].alias = g;
    }
    for (uint32_t l : smallWork) {
        outAlias[l].prob = 1.0f;
        outAlias[l].alias = l;
    }

    return true;
}

} // namespace usd_vk
