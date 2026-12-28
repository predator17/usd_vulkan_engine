// ============================================================================
// High-Speed Hardware-Spec DDS (DX10) Block Compressor for ASWF ALab Tailoring
// ============================================================================
// Encodes:
//   - BC7_UNORM_SRGB (DXGI 99) : Mode 6 (1-subset 4-bit idx, 8-bit parity ep) +
//                                Mode 1 (2-subset 64 partitions, 3-bit idx)
//   - BC7_UNORM      (DXGI 98) : Same Mode 6 + Mode 1 for unit-renormalized normals
//   - BC4_UNORM      (DXGI 80) : 8-level + 6-level/0/255 optimal scalar encoder
//   - BC6H_UF16      (DXGI 95) : 1-subset HDR modes 0x03 (10-bit), 0x07 (11+9),
//                                0x0B (12+8), 0x0F (16+4) in FP16 log space
//
// Zero external dependencies (pure C++20 STL). Compiled as a shared library
// loaded via ctypes from tools/alab_tailor/tailor_alab.py.
// ============================================================================

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <vector>

namespace {

// ----------------------------------------------------------------------------
// Bit-Writer for 128-bit BC7 / BC6H Blocks (LSB-first)
// ----------------------------------------------------------------------------
struct BitWriter128 {
    uint64_t lo = 0;
    uint64_t hi = 0;
    uint32_t pos = 0;

    inline void write(uint32_t val, uint32_t bits) {
        if (bits == 0)
            return;
        const uint64_t mask = (bits >= 64) ? ~uint64_t(0) : ((uint64_t(1) << bits) - 1u);
        const uint64_t v = static_cast<uint64_t>(val) & mask;
        if (pos < 64) {
            lo |= (v << pos);
            if (pos + bits > 64) {
                hi |= (v >> (64 - pos));
            }
        } else {
            hi |= (v << (pos - 64));
        }
        pos += bits;
    }

    inline void store(uint8_t out[16]) const {
        std::memcpy(out, &lo, 8);
        std::memcpy(out + 8, &hi, 8);
    }
};

// ----------------------------------------------------------------------------
// Color Space & FP16 Helpers
// ----------------------------------------------------------------------------
inline float clamp01(float x) {
    if (!std::isfinite(x) || x <= 0.0f)
        return 0.0f;
    if (x >= 1.0f)
        return 1.0f;
    return x;
}

inline float clampNonNeg(float x) {
    if (!std::isfinite(x) || x <= 0.0f)
        return 0.0f;
    return x;
}

// Exact Academy ACEScg (AP1, D60) -> Linear Rec.709 / sRGB (D65 via Bradford CAT)
// Matches TextureManager::convertAcesCgToLinearSrgb bit-for-bit.
inline void acesCgToLinearRec709(float& r, float& g, float& b) {
    const float inR = std::isfinite(r) ? r : 0.0f;
    const float inG = std::isfinite(g) ? g : 0.0f;
    const float inB = std::isfinite(b) ? b : 0.0f;
    const float outR = 1.70505099f * inR - 0.62179212f * inG - 0.08325887f * inB;
    const float outG = -0.13025642f * inR + 1.14080474f * inG - 0.01054832f * inB;
    const float outB = -0.02400336f * inR - 0.12896898f * inG + 1.15297233f * inB;
    r = (outR > 0.0f) ? outR : 0.0f;
    g = (outG > 0.0f) ? outG : 0.0f;
    b = (outB > 0.0f) ? outB : 0.0f;
}

inline uint8_t linearToSrgb8(float c) {
    c = clamp01(c);
    float s = (c <= 0.0031308f) ? (12.92f * c) : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
    int v = static_cast<int>(std::lround(clamp01(s) * 255.0f));
    return static_cast<uint8_t>(std::clamp(v, 0, 255));
}

inline uint8_t linearToUnorm8(float c) {
    int v = static_cast<int>(std::lround(clamp01(c) * 255.0f));
    return static_cast<uint8_t>(std::clamp(v, 0, 255));
}

// Convert non-negative float to IEEE-754 unsigned FP16 bit pattern in [0x0000, 0x7BFF]
inline uint16_t floatToUnsignedHalf(float f) {
    if (!std::isfinite(f) || f <= 0.0f)
        return 0u;
    if (f >= 65504.0f)
        return 0x7BFFu;
    uint32_t bits = 0;
    std::memcpy(&bits, &f, 4);
    const int exp = static_cast<int>((bits >> 23) & 0xFFu) - 127 + 15;
    const uint32_t mant = bits & 0x7FFFFFu;
    if (exp <= 0) {
        if (exp < -10)
            return 0u;
        const uint32_t m = (mant | 0x800000u) >> static_cast<uint32_t>(1 - exp);
        return static_cast<uint16_t>((m + 0x1000u) >> 13);
    }
    if (exp >= 31) {
        return 0x7BFFu;
    }
    uint32_t h = (static_cast<uint32_t>(exp) << 10) + ((mant + 0x1000u) >> 13);
    return static_cast<uint16_t>(std::min<uint32_t>(h, 0x7BFFu));
}

// ----------------------------------------------------------------------------
// High-Quality Area Resampling & Mipmap Generation
// ----------------------------------------------------------------------------
std::vector<float> resampleArea(const float* src, int srcW, int srcH, int dstW, int dstH, int channels,
                                bool renormalizeNormal) {
    std::vector<float> dst(static_cast<size_t>(dstW) * dstH * channels, 0.0f);
    if (srcW == dstW && srcH == dstH) {
        std::memcpy(dst.data(), src, dst.size() * sizeof(float));
        return dst;
    }

    const float scaleX = static_cast<float>(srcW) / static_cast<float>(dstW);
    const float scaleY = static_cast<float>(srcH) / static_cast<float>(dstH);

    for (int y = 0; y < dstH; ++y) {
        const float fy0 = y * scaleY;
        const float fy1 = (y + 1) * scaleY;
        const int iy0 = std::max(0, static_cast<int>(std::floor(fy0)));
        const int iy1 = std::min(srcH, static_cast<int>(std::ceil(fy1)));
        for (int x = 0; x < dstW; ++x) {
            const float fx0 = x * scaleX;
            const float fx1 = (x + 1) * scaleX;
            const int ix0 = std::max(0, static_cast<int>(std::floor(fx0)));
            const int ix1 = std::min(srcW, static_cast<int>(std::ceil(fx1)));

            float acc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            float wSum = 0.0f;
            for (int sy = iy0; sy < iy1; ++sy) {
                const float wy = std::min(fy1, static_cast<float>(sy + 1)) - std::max(fy0, static_cast<float>(sy));
                if (wy <= 0.0f)
                    continue;
                for (int sx = ix0; sx < ix1; ++sx) {
                    const float wx = std::min(fx1, static_cast<float>(sx + 1)) - std::max(fx0, static_cast<float>(sx));
                    if (wx <= 0.0f)
                        continue;
                    const float w = wx * wy;
                    const size_t sIdx = (static_cast<size_t>(sy) * srcW + sx) * channels;
                    if (renormalizeNormal && channels >= 3) {
                        acc[0] += (src[sIdx + 0] * 2.0f - 1.0f) * w;
                        acc[1] += (src[sIdx + 1] * 2.0f - 1.0f) * w;
                        acc[2] += (src[sIdx + 2] * 2.0f - 1.0f) * w;
                        if (channels == 4)
                            acc[3] += src[sIdx + 3] * w;
                    } else {
                        for (int c = 0; c < channels; ++c) {
                            acc[c] += src[sIdx + c] * w;
                        }
                    }
                    wSum += w;
                }
            }
            const float invW = (wSum > 0.0f) ? (1.0f / wSum) : 1.0f;
            const size_t dIdx = (static_cast<size_t>(y) * dstW + x) * channels;
            if (renormalizeNormal && channels >= 3) {
                float nx = acc[0] * invW;
                float ny = acc[1] * invW;
                float nz = acc[2] * invW;
                float len = std::sqrt(nx * nx + ny * ny + nz * nz);
                if (len > 1e-5f) {
                    nx /= len;
                    ny /= len;
                    nz /= len;
                } else {
                    nx = 0.0f;
                    ny = 0.0f;
                    nz = 1.0f;
                }
                dst[dIdx + 0] = clamp01(nx * 0.5f + 0.5f);
                dst[dIdx + 1] = clamp01(ny * 0.5f + 0.5f);
                dst[dIdx + 2] = clamp01(nz * 0.5f + 0.5f);
                if (channels == 4)
                    dst[dIdx + 3] = clamp01(acc[3] * invW);
            } else {
                for (int c = 0; c < channels; ++c) {
                    dst[dIdx + c] = acc[c] * invW;
                }
            }
        }
    }
    return dst;
}

std::vector<float> downsample2x2(const float* src, int srcW, int srcH, int& dstW, int& dstH, int channels,
                                 bool renormalizeNormal) {
    dstW = std::max(1, srcW >> 1);
    dstH = std::max(1, srcH >> 1);
    return resampleArea(src, srcW, srcH, dstW, dstH, channels, renormalizeNormal);
}

void flipRowsInPlace(float* data, int w, int h, int channels) {
    if (h < 2)
        return;
    const size_t rowFloats = static_cast<size_t>(w) * channels;
    std::vector<float> tmp(rowFloats);
    for (int y = 0; y < h / 2; ++y) {
        float* top = data + static_cast<size_t>(y) * rowFloats;
        float* bot = data + static_cast<size_t>(h - 1 - y) * rowFloats;
        std::memcpy(tmp.data(), top, rowFloats * sizeof(float));
        std::memcpy(top, bot, rowFloats * sizeof(float));
        std::memcpy(bot, tmp.data(), rowFloats * sizeof(float));
    }
}

uint32_t computeMipCount(int w, int h) {
    int m = std::max(w, h);
    uint32_t levels = 1;
    while (m > 1) {
        m >>= 1;
        ++levels;
    }
    return levels;
}

// ----------------------------------------------------------------------------
// DDS DX10 Header Writer (148 bytes, matches TextureManager::loadCompressedFromMemory)
// ----------------------------------------------------------------------------
bool writeDdsDx10File(const char* outPath, uint32_t width, uint32_t height, uint32_t mipLevels, uint32_t dxgiFormat,
                      uint32_t blockBytes, const std::vector<uint8_t>& payload) {
    uint8_t hdr[148];
    std::memset(hdr, 0, sizeof(hdr));
    auto putU32 = [&](size_t off, uint32_t v) { std::memcpy(hdr + off, &v, 4); };

    const uint32_t linearSize = ((std::max(1u, width) + 3u) / 4u) * ((std::max(1u, height) + 3u) / 4u) * blockBytes;

    putU32(0, 0x20534444u);                                        // "DDS "
    putU32(4, 124u);                                               // dwSize
    putU32(8, 0x1u | 0x2u | 0x4u | 0x1000u | 0x20000u | 0x80000u); // CAPS|HEIGHT|WIDTH|PF|MIPMAPCOUNT|LINEARSIZE
    putU32(12, height);
    putU32(16, width);
    putU32(20, linearSize);
    putU32(24, 1u); // dwDepth
    putU32(28, mipLevels);
    putU32(76, 32u);         // ddspf.dwSize
    putU32(80, 0x4u);        // DDPF_FOURCC
    putU32(84, 0x30315844u); // "DX10"
    putU32(108, (mipLevels > 1u) ? (0x1000u | 0x8u | 0x400000u) : 0x1000u);

    // DDS_HEADER_DXT10
    putU32(128, dxgiFormat);
    putU32(132, 3u); // D3D10_RESOURCE_DIMENSION_TEXTURE2D
    putU32(136, 0u); // miscFlag
    putU32(140, 1u); // arraySize
    putU32(144, 0u); // miscFlags2

    std::ofstream out(outPath, std::ios::binary | std::ios::trunc);
    if (!out.is_open())
        return false;
    out.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
    out.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
    return out.good();
}

// ============================================================================
// BC4_UNORM Block Encoder (8 bytes / 4x4 block)
// ============================================================================
void encodeBc4Block(const uint8_t px[16], uint8_t out[8]) {
    uint8_t mn = 255, mx = 0;
    for (int i = 0; i < 16; ++i) {
        if (px[i] < mn)
            mn = px[i];
        if (px[i] > mx)
            mx = px[i];
    }

    if (mn == mx) {
        out[0] = mn;
        out[1] = mn;
        std::memset(out + 2, 0, 6);
        return;
    }

    uint64_t bestErr = std::numeric_limits<uint64_t>::max();
    uint8_t bestE0 = mx, bestE1 = mn;
    uint8_t bestIdx[16] = {};

    auto eval8 = [&](uint8_t e0, uint8_t e1) {
        if (e0 <= e1)
            return;
        int pal[8];
        pal[0] = e0;
        pal[1] = e1;
        for (int k = 1; k <= 6; ++k) {
            pal[k + 1] = ((7 - k) * e0 + k * e1) / 7;
        }
        uint64_t err = 0;
        uint8_t idx[16];
        for (int i = 0; i < 16; ++i) {
            int p = px[i];
            int bD = 1000000, bK = 0;
            for (int k = 0; k < 8; ++k) {
                int d = p - pal[k];
                int d2 = d * d;
                if (d2 < bD) {
                    bD = d2;
                    bK = k;
                }
            }
            err += static_cast<uint64_t>(bD);
            idx[i] = static_cast<uint8_t>(bK);
            if (err >= bestErr)
                return;
        }
        bestErr = err;
        bestE0 = e0;
        bestE1 = e1;
        std::memcpy(bestIdx, idx, 16);
    };

    auto eval6 = [&](uint8_t e0, uint8_t e1) {
        if (e0 > e1)
            return;
        int pal[8];
        pal[0] = e0;
        pal[1] = e1;
        for (int k = 1; k <= 4; ++k) {
            pal[k + 1] = ((5 - k) * e0 + k * e1) / 5;
        }
        pal[6] = 0;
        pal[7] = 255;
        uint64_t err = 0;
        uint8_t idx[16];
        for (int i = 0; i < 16; ++i) {
            int p = px[i];
            int bD = 1000000, bK = 0;
            for (int k = 0; k < 8; ++k) {
                int d = p - pal[k];
                int d2 = d * d;
                if (d2 < bD) {
                    bD = d2;
                    bK = k;
                }
            }
            err += static_cast<uint64_t>(bD);
            idx[i] = static_cast<uint8_t>(bK);
            if (err >= bestErr)
                return;
        }
        bestErr = err;
        bestE0 = e0;
        bestE1 = e1;
        std::memcpy(bestIdx, idx, 16);
    };

    // 1. Standard 8-level mode + least-squares refinement
    eval8(mx, mn);
    {
        // One LS pass on 8-level weights
        static constexpr float kW8[8] = {0.0f,        1.0f,        1.0f / 7.0f, 2.0f / 7.0f,
                                         3.0f / 7.0f, 4.0f / 7.0f, 5.0f / 7.0f, 6.0f / 7.0f};
        float a00 = 0, a01 = 0, a11 = 0, b0 = 0, b1 = 0;
        for (int i = 0; i < 16; ++i) {
            float w1 = kW8[bestIdx[i]];
            float w0 = 1.0f - w1;
            a00 += w0 * w0;
            a01 += w0 * w1;
            a11 += w1 * w1;
            b0 += w0 * px[i];
            b1 += w1 * px[i];
        }
        float det = a00 * a11 - a01 * a01;
        if (det > 1e-4f) {
            int ne0 = std::clamp(static_cast<int>(std::lround((a11 * b0 - a01 * b1) / det)), 0, 255);
            int ne1 = std::clamp(static_cast<int>(std::lround((a00 * b1 - a01 * b0) / det)), 0, 255);
            if (ne0 < ne1)
                std::swap(ne0, ne1);
            if (ne0 > ne1)
                eval8(static_cast<uint8_t>(ne0), static_cast<uint8_t>(ne1));
        }
    }

    // 2. 6-level + explicit 0 & 255 mode (optimal for sharp opacity/metallic edges)
    uint8_t mnIn = 255, mxIn = 0;
    bool hasIn = false;
    for (int i = 0; i < 16; ++i) {
        if (px[i] > 0 && px[i] < 255) {
            if (px[i] < mnIn)
                mnIn = px[i];
            if (px[i] > mxIn)
                mxIn = px[i];
            hasIn = true;
        }
    }
    if (hasIn) {
        eval6(mnIn, mxIn);
    } else {
        eval6(0, 255);
    }

    out[0] = bestE0;
    out[1] = bestE1;
    uint64_t idxBits = 0;
    for (int i = 0; i < 16; ++i) {
        idxBits |= (static_cast<uint64_t>(bestIdx[i] & 7u) << (3 * i));
    }
    std::memcpy(out + 2, &idxBits, 6);
}

// ============================================================================
// BC7 Block Encoder (Mode 6 + Mode 1 with all 64 Khronos 2-subset partitions)
// ============================================================================
static constexpr uint32_t kBc7Weight3[8] = {0, 9, 18, 27, 37, 46, 55, 64};
static constexpr uint32_t kBc7Weight4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

// Khronos Data Format Spec §17.2.10 Table 157: BC7 2-subset 64 partitions
static constexpr uint8_t kBc7Partition2[64][16] = {
    {0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1}, {0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1},
    {0, 1, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1}, {0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 1, 1, 1},
    {0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 1, 1}, {0, 0, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1},
    {0, 0, 0, 1, 0, 0, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1}, {0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 1, 0, 1, 1, 1},
    {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 1}, {0, 0, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
    {0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 1, 1, 1, 1, 1, 1}, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 1, 1},
    {0, 0, 0, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1}, {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1},
    {0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1}, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1},
    {0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 1, 0, 1, 1, 1, 1}, {0, 1, 1, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0},
    {0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 1, 0}, {0, 1, 1, 1, 0, 0, 1, 1, 0, 0, 0, 1, 0, 0, 0, 0},
    {0, 0, 1, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0}, {0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0, 1, 1, 1, 0},
    {0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0}, {0, 1, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 0, 1},
    {0, 0, 1, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0}, {0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0},
    {0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0}, {0, 0, 1, 1, 0, 1, 1, 0, 0, 1, 1, 0, 1, 1, 0, 0},
    {0, 0, 0, 1, 0, 1, 1, 1, 1, 1, 1, 0, 1, 0, 0, 0}, {0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0},
    {0, 1, 1, 1, 0, 0, 0, 1, 1, 0, 0, 0, 1, 1, 1, 0}, {0, 0, 1, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 1, 0, 0},
    {0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1}, {0, 0, 0, 0, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1},
    {0, 1, 0, 1, 1, 0, 1, 0, 0, 1, 0, 1, 1, 0, 1, 0}, {0, 0, 1, 1, 0, 0, 1, 1, 1, 1, 0, 0, 1, 1, 0, 0},
    {0, 0, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 0, 0}, {0, 1, 0, 1, 0, 1, 0, 1, 1, 0, 1, 0, 1, 0, 1, 0},
    {0, 1, 1, 0, 1, 0, 0, 1, 0, 1, 1, 0, 1, 0, 0, 1}, {0, 1, 0, 1, 1, 0, 1, 0, 1, 0, 1, 0, 0, 1, 0, 1},
    {0, 1, 1, 1, 0, 0, 1, 1, 1, 1, 0, 0, 1, 1, 1, 0}, {0, 0, 0, 1, 0, 0, 1, 1, 1, 1, 0, 0, 1, 0, 0, 0},
    {0, 0, 1, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 1, 0, 0}, {0, 0, 1, 1, 1, 0, 1, 1, 1, 1, 0, 1, 1, 1, 0, 0},
    {0, 1, 1, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0, 1, 1, 0}, {0, 0, 1, 1, 1, 1, 0, 0, 1, 1, 0, 0, 0, 0, 1, 1},
    {0, 1, 1, 0, 0, 1, 1, 0, 1, 0, 0, 1, 1, 0, 0, 1}, {0, 0, 0, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 0, 0, 0},
    {0, 1, 0, 0, 1, 1, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0}, {0, 0, 1, 0, 0, 1, 1, 1, 0, 0, 1, 0, 0, 0, 0, 0},
    {0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 1, 1, 0, 0, 1, 0}, {0, 0, 0, 0, 0, 1, 0, 0, 1, 1, 1, 0, 0, 1, 0, 0},
    {0, 1, 1, 0, 1, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 1}, {0, 0, 1, 1, 0, 1, 1, 0, 1, 1, 0, 0, 1, 0, 0, 1},
    {0, 1, 1, 0, 0, 0, 1, 1, 1, 0, 0, 1, 1, 1, 0, 0}, {0, 0, 1, 1, 1, 0, 0, 1, 1, 1, 0, 0, 0, 1, 1, 0},
    {0, 1, 1, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 0, 0, 1}, {0, 1, 1, 0, 0, 0, 1, 1, 0, 0, 1, 1, 1, 0, 0, 1},
    {0, 1, 1, 1, 1, 1, 1, 0, 1, 0, 0, 0, 0, 0, 0, 1}, {0, 0, 0, 1, 1, 0, 0, 0, 1, 1, 1, 0, 0, 1, 1, 1},
    {0, 0, 0, 0, 1, 1, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1}, {0, 0, 1, 1, 0, 0, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0},
    {0, 0, 1, 0, 0, 0, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0}, {0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 1, 1, 0, 1, 1, 1}};

static constexpr uint8_t kBc7Anchor2[64] = {15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,
                                            15, 2,  8,  2,  2,  8,  8,  15, 2,  8,  2,  2,  8,  8,  2,  2,
                                            15, 15, 6,  8,  2,  8,  15, 15, 2,  8,  2,  2,  2,  15, 15, 6,
                                            6,  2,  6,  8,  15, 15, 2,  2,  15, 15, 15, 15, 15, 2,  2,  15};

inline int bc7Interp(int e0, int e1, uint32_t w) {
    return ((64 - static_cast<int>(w)) * e0 + static_cast<int>(w) * e1 + 32) >> 6;
}

// Compute PCA principal axis & min/max endpoints on a subset of RGBA pixels
void fitSubsetEndpoints(const uint8_t px[16][4], const uint8_t* indices, int count, bool useAlpha, float outE0[4],
                        float outE1[4]) {
    float mean[4] = {0, 0, 0, 0};
    for (int k = 0; k < count; ++k) {
        const uint8_t* p = px[indices[k]];
        for (int c = 0; c < 4; ++c)
            mean[c] += p[c];
    }
    const float invN = 1.0f / static_cast<float>(count);
    for (int c = 0; c < 4; ++c)
        mean[c] *= invN;

    // 4x4 covariance (only 3x3 if !useAlpha) and per-channel bounding box
    const int dims = useAlpha ? 4 : 3;
    float cov[4][4] = {};
    float minC[4] = {255.0f, 255.0f, 255.0f, 255.0f};
    float maxC[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    for (int k = 0; k < count; ++k) {
        const uint8_t* p = px[indices[k]];
        float d[4] = {p[0] - mean[0], p[1] - mean[1], p[2] - mean[2], useAlpha ? (p[3] - mean[3]) : 0.0f};
        for (int i = 0; i < dims; ++i) {
            const float pc = static_cast<float>(p[i]);
            if (pc < minC[i])
                minC[i] = pc;
            if (pc > maxC[i])
                maxC[i] = pc;
            for (int j = i; j < dims; ++j)
                cov[i][j] += d[i] * d[j];
        }
    }
    for (int i = 0; i < dims; ++i)
        for (int j = 0; j < i; ++j)
            cov[i][j] = cov[j][i];

    // Robust PCA seed: pick best non-degenerate candidate from bbox diagonal (maxC - minC)
    // and covariance columns (guaranteed non-orthogonal to principal eigenvector, preventing
    // collapse on red-green / opposing-normal dR+dG+dB==0 blocks).
    float axis[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float bestScore = -1.0f;
    float cands[5][4] = {};
    for (int i = 0; i < dims; ++i)
        cands[0][i] = maxC[i] - minC[i];
    for (int k = 0; k < dims; ++k)
        for (int i = 0; i < dims; ++i)
            cands[1 + k][i] = cov[i][k];

    for (int c = 0; c <= dims; ++c) {
        float cNorm2 = 0.0f;
        for (int i = 0; i < dims; ++i)
            cNorm2 += cands[c][i] * cands[c][i];
        if (cNorm2 < 1e-8f)
            continue;
        float nxt[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        for (int i = 0; i < dims; ++i)
            for (int j = 0; j < dims; ++j)
                nxt[i] += cov[i][j] * cands[c][j];
        float nNorm2 = 0.0f;
        for (int i = 0; i < dims; ++i)
            nNorm2 += nxt[i] * nxt[i];
        const float score = nNorm2 / cNorm2;
        if (score > bestScore && nNorm2 > 1e-12f) {
            bestScore = score;
            const float invN = 1.0f / std::sqrt(nNorm2);
            for (int i = 0; i < dims; ++i)
                axis[i] = nxt[i] * invN;
        }
    }
    if (bestScore <= 0.0f) {
        // Fallback to bbox diagonal (or unit X if constant)
        float dNorm2 = 0.0f;
        for (int i = 0; i < dims; ++i)
            dNorm2 += cands[0][i] * cands[0][i];
        if (dNorm2 > 1e-8f) {
            const float invN = 1.0f / std::sqrt(dNorm2);
            for (int i = 0; i < dims; ++i)
                axis[i] = cands[0][i] * invN;
        } else {
            axis[0] = 1.0f;
        }
    }

    // Power iteration for principal axis (6 steps from robust seed)
    for (int it = 0; it < 6; ++it) {
        float nxt[4] = {0, 0, 0, 0};
        for (int i = 0; i < dims; ++i)
            for (int j = 0; j < dims; ++j)
                nxt[i] += cov[i][j] * axis[j];
        float norm = 0.0f;
        for (int i = 0; i < dims; ++i)
            norm += nxt[i] * nxt[i];
        if (norm < 1e-8f)
            break;
        float invNorm = 1.0f / std::sqrt(norm);
        for (int i = 0; i < dims; ++i)
            axis[i] = nxt[i] * invNorm;
    }

    float minP = 1e30f, maxP = -1e30f;
    int minK = 0, maxK = 0;
    for (int k = 0; k < count; ++k) {
        const uint8_t* p = px[indices[k]];
        float proj = (p[0] - mean[0]) * axis[0] + (p[1] - mean[1]) * axis[1] + (p[2] - mean[2]) * axis[2] +
                     (useAlpha ? (p[3] - mean[3]) * axis[3] : 0.0f);
        if (proj < minP) {
            minP = proj;
            minK = k;
        }
        if (proj > maxP) {
            maxP = proj;
            maxK = k;
        }
    }
    for (int c = 0; c < 4; ++c) {
        outE0[c] = static_cast<float>(px[indices[minK]][c]);
        outE1[c] = static_cast<float>(px[indices[maxK]][c]);
    }
    if (!useAlpha) {
        outE0[3] = 255.0f;
        outE1[3] = 255.0f;
    }
}

void refineEndpointsLS(const uint8_t px[16][4], const uint8_t* subsetIdx, int count, const uint32_t* weightTable,
                       int numLevels, bool useAlpha, float e0[4], float e1[4]) {
    const int dims = useAlpha ? 4 : 3;
    for (int iter = 0; iter < 2; ++iter) {
        float dir[4] = {e1[0] - e0[0], e1[1] - e0[1], e1[2] - e0[2], useAlpha ? (e1[3] - e0[3]) : 0.0f};
        float len2 = dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2] + dir[3] * dir[3];
        if (len2 < 1e-4f)
            break;
        float invLen2 = 1.0f / len2;

        float a00 = 0, a01 = 0, a11 = 0;
        float b0[4] = {}, b1[4] = {};
        for (int k = 0; k < count; ++k) {
            const uint8_t* p = px[subsetIdx[k]];
            float t = ((p[0] - e0[0]) * dir[0] + (p[1] - e0[1]) * dir[1] + (p[2] - e0[2]) * dir[2] +
                       (useAlpha ? (p[3] - e0[3]) * dir[3] : 0.0f)) *
                      invLen2;
            t = std::clamp(t, 0.0f, 1.0f);
            int q = std::clamp(static_cast<int>(std::lround(t * (numLevels - 1))), 0, numLevels - 1);
            float w1 = static_cast<float>(weightTable[q]) * (1.0f / 64.0f);
            float w0 = 1.0f - w1;
            a00 += w0 * w0;
            a01 += w0 * w1;
            a11 += w1 * w1;
            for (int c = 0; c < dims; ++c) {
                b0[c] += w0 * p[c];
                b1[c] += w1 * p[c];
            }
        }
        float det = a00 * a11 - a01 * a01;
        if (det < 1e-4f)
            break;
        float invDet = 1.0f / det;
        for (int c = 0; c < dims; ++c) {
            e0[c] = std::clamp((a11 * b0[c] - a01 * b1[c]) * invDet, 0.0f, 255.0f);
            e1[c] = std::clamp((a00 * b1[c] - a01 * b0[c]) * invDet, 0.0f, 255.0f);
        }
    }
}

struct Mode6Result {
    uint64_t err;
    uint8_t ep0[4]; // 7-bit stored values
    uint8_t ep1[4]; // 7-bit stored values
    uint8_t p0;
    uint8_t p1;
    uint8_t idx[16];
};

Mode6Result encodeBc7Mode6(const uint8_t px[16][4], bool useAlpha) {
    static constexpr uint8_t kAll[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};

    // Fast path: check constant block
    bool isConst = true;
    for (int i = 1; i < 16; ++i) {
        if (px[i][0] != px[0][0] || px[i][1] != px[0][1] || px[i][2] != px[0][2] ||
            (useAlpha && px[i][3] != px[0][3])) {
            isConst = false;
            break;
        }
    }

    Mode6Result best{};
    best.err = std::numeric_limits<uint64_t>::max();

    float fe0[4], fe1[4];
    if (isConst) {
        for (int c = 0; c < 4; ++c)
            fe0[c] = fe1[c] = static_cast<float>(px[0][c]);
        if (!useAlpha) {
            fe0[3] = fe1[3] = 255.0f;
        }
    } else {
        fitSubsetEndpoints(px, kAll, 16, useAlpha, fe0, fe1);
        refineEndpointsLS(px, kAll, 16, kBc7Weight4, 16, useAlpha, fe0, fe1);
    }

    // Evaluate all 4 (p0, p1) parity combinations with exact Mode 6 8-bit endpoints
    for (uint8_t p0 = 0; p0 <= 1; ++p0) {
        uint8_t q0[4], d0[4];
        for (int c = 0; c < 4; ++c) {
            int target = static_cast<int>(std::lround(fe0[c]));
            int v7 = std::clamp((target - static_cast<int>(p0) + 1) >> 1, 0, 127);
            q0[c] = static_cast<uint8_t>(v7);
            d0[c] = static_cast<uint8_t>((v7 << 1) | p0);
        }
        if (!useAlpha) {
            q0[3] = 127;
            d0[3] = static_cast<uint8_t>((127 << 1) | p0);
        }

        for (uint8_t p1 = 0; p1 <= 1; ++p1) {
            uint8_t q1[4], d1[4];
            for (int c = 0; c < 4; ++c) {
                int target = static_cast<int>(std::lround(fe1[c]));
                int v7 = std::clamp((target - static_cast<int>(p1) + 1) >> 1, 0, 127);
                q1[c] = static_cast<uint8_t>(v7);
                d1[c] = static_cast<uint8_t>((v7 << 1) | p1);
            }
            if (!useAlpha) {
                q1[3] = 127;
                d1[3] = static_cast<uint8_t>((127 << 1) | p1);
            }

            // Build 16-entry exact palette
            int pal[16][4];
            for (int k = 0; k < 16; ++k) {
                for (int c = 0; c < 4; ++c) {
                    pal[k][c] = bc7Interp(d0[c], d1[c], kBc7Weight4[k]);
                }
            }

            uint64_t err = 0;
            uint8_t idx[16];
            for (int i = 0; i < 16; ++i) {
                int bD = 100000000, bK = 0;
                for (int k = 0; k < 16; ++k) {
                    int dr = px[i][0] - pal[k][0];
                    int dg = px[i][1] - pal[k][1];
                    int db = px[i][2] - pal[k][2];
                    int d2 = dr * dr + dg * dg + db * db;
                    if (useAlpha) {
                        int da = px[i][3] - pal[k][3];
                        d2 += da * da;
                    }
                    if (d2 < bD) {
                        bD = d2;
                        bK = k;
                    }
                }
                err += static_cast<uint64_t>(bD);
                idx[i] = static_cast<uint8_t>(bK);
                if (err >= best.err)
                    break;
            }
            if (err < best.err) {
                best.err = err;
                std::memcpy(best.ep0, q0, 4);
                std::memcpy(best.ep1, q1, 4);
                best.p0 = p0;
                best.p1 = p1;
                std::memcpy(best.idx, idx, 16);
            }
        }
    }
    return best;
}

void packBc7Mode6(Mode6Result& r, uint8_t out[16]) {
    // Anchor pixel 0 must have MSB == 0 (idx[0] < 8)
    if (r.idx[0] >= 8) {
        for (int c = 0; c < 4; ++c)
            std::swap(r.ep0[c], r.ep1[c]);
        std::swap(r.p0, r.p1);
        for (int i = 0; i < 16; ++i)
            r.idx[i] = static_cast<uint8_t>(15 - r.idx[i]);
    }
    BitWriter128 bw;
    bw.write(0x40u, 7); // Mode 6
    for (int c = 0; c < 4; ++c) {
        bw.write(r.ep0[c], 7);
        bw.write(r.ep1[c], 7);
    }
    bw.write(r.p0, 1);
    bw.write(r.p1, 1);
    bw.write(r.idx[0], 3);
    for (int i = 1; i < 16; ++i) {
        bw.write(r.idx[i], 4);
    }
    bw.store(out);
}

struct Mode1Result {
    uint64_t err;
    uint8_t partition;
    uint8_t ep[4][3]; // 6-bit stored values: [0]=s0e0, [1]=s0e1, [2]=s1e0, [3]=s1e1
    uint8_t p[2];     // shared P-bit per subset
    uint8_t idx[16];  // 3-bit indices
};

inline uint8_t decodeMode1Ep(uint8_t v6, uint8_t pbit) {
    uint8_t q7 = static_cast<uint8_t>((v6 << 1) | pbit);
    return static_cast<uint8_t>((q7 << 1) | (q7 >> 6));
}

// Evaluate one subset in Mode 1 (6-bit endpoints + 1 shared P-bit, 3-bit indices)
uint64_t evalMode1Subset(const uint8_t px[16][4], const uint8_t* subIdx, int count, uint8_t outEp0[3],
                         uint8_t outEp1[3], uint8_t& outP, uint8_t outIdx[16]) {
    float fe0[4], fe1[4];
    fitSubsetEndpoints(px, subIdx, count, false, fe0, fe1);
    refineEndpointsLS(px, subIdx, count, kBc7Weight3, 8, false, fe0, fe1);

    uint64_t bestErr = std::numeric_limits<uint64_t>::max();
    uint8_t bestQ0[3] = {}, bestQ1[3] = {}, bestP = 0;
    uint8_t bestI[16] = {};

    for (uint8_t pbit = 0; pbit <= 1; ++pbit) {
        uint8_t q0[3], q1[3], d0[3], d1[3];
        for (int c = 0; c < 3; ++c) {
            // Find closest 6-bit value given pbit
            auto quant6 = [&](float f) -> uint8_t {
                int target = static_cast<int>(std::lround(f));
                int est = std::clamp((target - (pbit ? 2 : 0)) >> 2, 0, 63);
                int bestV = est, bestD = 1000;
                for (int v = std::max(0, est - 1); v <= std::min(63, est + 1); ++v) {
                    int dec = decodeMode1Ep(static_cast<uint8_t>(v), pbit);
                    int d = std::abs(target - dec);
                    if (d < bestD) {
                        bestD = d;
                        bestV = v;
                    }
                }
                return static_cast<uint8_t>(bestV);
            };
            q0[c] = quant6(fe0[c]);
            q1[c] = quant6(fe1[c]);
            d0[c] = decodeMode1Ep(q0[c], pbit);
            d1[c] = decodeMode1Ep(q1[c], pbit);
        }

        int pal[8][3];
        for (int k = 0; k < 8; ++k) {
            for (int c = 0; c < 3; ++c) {
                pal[k][c] = bc7Interp(d0[c], d1[c], kBc7Weight3[k]);
            }
        }

        uint64_t err = 0;
        uint8_t localI[16];
        for (int m = 0; m < count; ++m) {
            int i = subIdx[m];
            int bD = 100000000, bK = 0;
            for (int k = 0; k < 8; ++k) {
                int dr = px[i][0] - pal[k][0];
                int dg = px[i][1] - pal[k][1];
                int db = px[i][2] - pal[k][2];
                int d2 = dr * dr + dg * dg + db * db;
                if (d2 < bD) {
                    bD = d2;
                    bK = k;
                }
            }
            err += static_cast<uint64_t>(bD);
            localI[m] = static_cast<uint8_t>(bK);
            if (err >= bestErr)
                break;
        }
        if (err < bestErr) {
            bestErr = err;
            std::memcpy(bestQ0, q0, 3);
            std::memcpy(bestQ1, q1, 3);
            bestP = pbit;
            for (int m = 0; m < count; ++m)
                bestI[m] = localI[m];
        }
    }

    std::memcpy(outEp0, bestQ0, 3);
    std::memcpy(outEp1, bestQ1, 3);
    outP = bestP;
    for (int m = 0; m < count; ++m)
        outIdx[subIdx[m]] = bestI[m];
    return bestErr;
}

Mode1Result encodeBc7Mode1(const uint8_t px[16][4], uint64_t currentBestErr) {
    Mode1Result best{};
    best.err = currentBestErr;

    // Score all 64 partitions by within-subset RGB variance (super fast, exact 2-means score!)
    struct PartScore {
        float score;
        uint8_t part;
    };
    PartScore scores[64];

    for (uint8_t p = 0; p < 64; ++p) {
        int s0[3] = {0, 0, 0}, s1[3] = {0, 0, 0};
        int c0 = 0, c1 = 0;
        for (int i = 0; i < 16; ++i) {
            if (kBc7Partition2[p][i] == 0) {
                s0[0] += px[i][0];
                s0[1] += px[i][1];
                s0[2] += px[i][2];
                ++c0;
            } else {
                s1[0] += px[i][0];
                s1[1] += px[i][1];
                s1[2] += px[i][2];
                ++c1;
            }
        }
        // Maximize between-subset squared sum (equivalent to minimizing within-subset variance)
        float b0 = (c0 > 0) ? (static_cast<float>(s0[0] * s0[0] + s0[1] * s0[1] + s0[2] * s0[2]) / c0) : 0.0f;
        float b1 = (c1 > 0) ? (static_cast<float>(s1[0] * s1[0] + s1[1] * s1[1] + s1[2] * s1[2]) / c1) : 0.0f;
        scores[p] = {-(b0 + b1), p};
    }

    // Select top 8 candidate partitions
    constexpr int kTopK = 8;
    std::partial_sort(scores, scores + kTopK, scores + 64,
                      [](const PartScore& a, const PartScore& b) { return a.score < b.score; });

    for (int t = 0; t < kTopK; ++t) {
        const uint8_t part = scores[t].part;
        uint8_t s0[16], s1[16];
        int c0 = 0, c1 = 0;
        for (int i = 0; i < 16; ++i) {
            if (kBc7Partition2[part][i] == 0)
                s0[c0++] = static_cast<uint8_t>(i);
            else
                s1[c1++] = static_cast<uint8_t>(i);
        }
        if (c0 == 0 || c1 == 0)
            continue;

        Mode1Result cand{};
        cand.partition = part;
        uint64_t e0 = evalMode1Subset(px, s0, c0, cand.ep[0], cand.ep[1], cand.p[0], cand.idx);
        if (e0 >= best.err)
            continue;
        uint64_t e1 = evalMode1Subset(px, s1, c1, cand.ep[2], cand.ep[3], cand.p[1], cand.idx);
        if (e0 + e1 < best.err) {
            cand.err = e0 + e1;
            best = cand;
        }
    }
    return best;
}

void packBc7Mode1(Mode1Result& r, uint8_t out[16]) {
    const uint8_t a1 = kBc7Anchor2[r.partition];
    if (r.idx[0] >= 4) {
        for (int c = 0; c < 3; ++c)
            std::swap(r.ep[0][c], r.ep[1][c]);
        for (int i = 0; i < 16; ++i)
            if (kBc7Partition2[r.partition][i] == 0)
                r.idx[i] = static_cast<uint8_t>(7 - r.idx[i]);
    }
    if (r.idx[a1] >= 4) {
        for (int c = 0; c < 3; ++c)
            std::swap(r.ep[2][c], r.ep[3][c]);
        for (int i = 0; i < 16; ++i)
            if (kBc7Partition2[r.partition][i] == 1)
                r.idx[i] = static_cast<uint8_t>(7 - r.idx[i]);
    }

    BitWriter128 bw;
    bw.write(0x02u, 2); // Mode 1
    bw.write(r.partition, 6);
    for (int c = 0; c < 3; ++c) {
        for (int e = 0; e < 4; ++e) {
            bw.write(r.ep[e][c], 6);
        }
    }
    bw.write(r.p[0], 1);
    bw.write(r.p[1], 1);
    for (int i = 0; i < 16; ++i) {
        const uint32_t bits = (i == 0 || i == a1) ? 2u : 3u;
        bw.write(r.idx[i], bits);
    }
    bw.store(out);
}

void encodeBc7Block(const uint8_t px[16][4], bool isOpaque, uint8_t out[16]) {
    Mode6Result m6 = encodeBc7Mode6(px, !isOpaque);
    // Early-out if Mode 6 is already very accurate (avg squared RGB error <= 14 per pixel -> RMSE < 2.2)
    if (!isOpaque || m6.err <= 224u) {
        packBc7Mode6(m6, out);
        return;
    }
    Mode1Result m1 = encodeBc7Mode1(px, m6.err);
    if (m1.err < m6.err) {
        packBc7Mode1(m1, out);
    } else {
        packBc7Mode6(m6, out);
    }
}

// ============================================================================
// BC6H_UF16 Block Encoder (Modes 0x03, 0x07, 0x0B, 0x0F — 1-subset HDR)
// ============================================================================
// Exact Khronos Data Format Spec §16.2.1 unsigned unquantize (output in [0..65535])
inline int bc6hUnquantizeSpecU(int val, int bits) {
    if (bits >= 15)
        return val;
    if (val == 0)
        return 0;
    if (val == ((1 << bits) - 1))
        return 0xFFFF;
    return ((val << 15) + 0x4000) >> (bits - 1);
}

inline int bc6hFinishUnquantizeU(int v) {
    return (v * 31) >> 6;
}

inline int bc6hQuantizeU(int halfVal, int bits) {
    // Map FP16 [0..31743] -> pre-finish [0..65535] -> [0..(1<<bits)-1]
    const int pre = std::clamp((halfVal * 64 + 31) / 31, 0, 65535);
    if (bits >= 15) {
        const int maxQ = (1 << bits) - 1;
        int bestQ = std::min(pre, maxQ), bestD = 1000000;
        for (int q = std::max(0, pre - 2); q <= std::min(maxQ, pre + 2); ++q) {
            int h = bc6hFinishUnquantizeU(q);
            int d = std::abs(h - halfVal);
            if (d < bestD) {
                bestD = d;
                bestQ = q;
            }
        }
        return bestQ;
    }
    const int maxQ = (1 << bits) - 1;
    int est = std::clamp((pre << (bits - 1)) >> 15, 0, maxQ);
    int bestQ = est, bestD = 1000000;
    for (int q = std::max(0, est - 1); q <= std::min(maxQ, est + 1); ++q) {
        int h = bc6hFinishUnquantizeU(bc6hUnquantizeSpecU(q, bits));
        int d = std::abs(h - halfVal);
        if (d < bestD) {
            bestD = d;
            bestQ = q;
        }
    }
    return bestQ;
}

inline int signExtend(int val, int bits) {
    const int shift = 32 - bits;
    return (val << shift) >> shift;
}

inline uint32_t reverseBits(uint32_t v, int bits) {
    uint32_t r = 0;
    for (int i = 0; i < bits; ++i) {
        r = (r << 1) | ((v >> i) & 1u);
    }
    return r;
}

void encodeBc6hBlock(const float rgb[16][3], uint8_t out[16]) {
    // Convert 16 RGB pixels to unsigned FP16 bit integers [0..31743] (piecewise-logarithmic HDR metric!)
    int hp[16][3];
    for (int i = 0; i < 16; ++i) {
        hp[i][0] = floatToUnsignedHalf(rgb[i][0]);
        hp[i][1] = floatToUnsignedHalf(rgb[i][1]);
        hp[i][2] = floatToUnsignedHalf(rgb[i][2]);
    }

    // PCA principal axis in FP16 integer space
    float mean[3] = {0, 0, 0};
    for (int i = 0; i < 16; ++i)
        for (int c = 0; c < 3; ++c)
            mean[c] += hp[i][c];
    for (int c = 0; c < 3; ++c)
        mean[c] *= (1.0f / 16.0f);

    float cov[3][3] = {};
    float minC[3] = {31743.0f, 31743.0f, 31743.0f};
    float maxC[3] = {0.0f, 0.0f, 0.0f};
    for (int i = 0; i < 16; ++i) {
        float d[3] = {hp[i][0] - mean[0], hp[i][1] - mean[1], hp[i][2] - mean[2]};
        for (int a = 0; a < 3; ++a) {
            const float vc = static_cast<float>(hp[i][a]);
            if (vc < minC[a])
                minC[a] = vc;
            if (vc > maxC[a])
                maxC[a] = vc;
            for (int b = a; b < 3; ++b)
                cov[a][b] += d[a] * d[b];
        }
    }
    cov[1][0] = cov[0][1];
    cov[2][0] = cov[0][2];
    cov[2][1] = cov[1][2];

    // Robust PCA seed: choose best non-degenerate vector from bbox diagonal (maxC - minC)
    // and covariance columns so dR+dG+dB==0 blocks never collapse to a solid color.
    float axis[3] = {0.0f, 0.0f, 0.0f};
    float bestScore = -1.0f;
    float cands[4][3] = {
        {maxC[0] - minC[0], maxC[1] - minC[1], maxC[2] - minC[2]},
        {cov[0][0], cov[1][0], cov[2][0]},
        {cov[0][1], cov[1][1], cov[2][1]},
        {cov[0][2], cov[1][2], cov[2][2]},
    };
    for (int c = 0; c < 4; ++c) {
        const float cNorm2 = cands[c][0] * cands[c][0] + cands[c][1] * cands[c][1] + cands[c][2] * cands[c][2];
        if (cNorm2 < 1e-8f)
            continue;
        float nxt[3] = {0, 0, 0};
        for (int a = 0; a < 3; ++a)
            for (int b = 0; b < 3; ++b)
                nxt[a] += cov[a][b] * cands[c][b];
        const float nNorm2 = nxt[0] * nxt[0] + nxt[1] * nxt[1] + nxt[2] * nxt[2];
        const float score = nNorm2 / cNorm2;
        if (score > bestScore && nNorm2 > 1e-12f) {
            bestScore = score;
            const float invN = 1.0f / std::sqrt(nNorm2);
            axis[0] = nxt[0] * invN;
            axis[1] = nxt[1] * invN;
            axis[2] = nxt[2] * invN;
        }
    }
    if (bestScore <= 0.0f) {
        const float dNorm2 = cands[0][0] * cands[0][0] + cands[0][1] * cands[0][1] + cands[0][2] * cands[0][2];
        if (dNorm2 > 1e-8f) {
            const float invN = 1.0f / std::sqrt(dNorm2);
            axis[0] = cands[0][0] * invN;
            axis[1] = cands[0][1] * invN;
            axis[2] = cands[0][2] * invN;
        } else {
            axis[0] = 1.0f;
        }
    }

    for (int it = 0; it < 6; ++it) {
        float nxt[3] = {0, 0, 0};
        for (int a = 0; a < 3; ++a)
            for (int b = 0; b < 3; ++b)
                nxt[a] += cov[a][b] * axis[b];
        float norm = nxt[0] * nxt[0] + nxt[1] * nxt[1] + nxt[2] * nxt[2];
        if (norm < 1e-8f)
            break;
        float invN = 1.0f / std::sqrt(norm);
        axis[0] = nxt[0] * invN;
        axis[1] = nxt[1] * invN;
        axis[2] = nxt[2] * invN;
    }

    float minP = 1e30f, maxP = -1e30f;
    int minI = 0, maxI = 0;
    for (int i = 0; i < 16; ++i) {
        float proj = (hp[i][0] - mean[0]) * axis[0] + (hp[i][1] - mean[1]) * axis[1] + (hp[i][2] - mean[2]) * axis[2];
        if (proj < minP) {
            minP = proj;
            minI = i;
        }
        if (proj > maxP) {
            maxP = proj;
            maxI = i;
        }
    }

    float fe0[3], fe1[3];
    for (int c = 0; c < 3; ++c) {
        fe0[c] = static_cast<float>(hp[minI][c]);
        fe1[c] = static_cast<float>(hp[maxI][c]);
    }

    // 2 iterations of least-squares refinement in FP16 bit space
    for (int it = 0; it < 2; ++it) {
        float dir[3] = {fe1[0] - fe0[0], fe1[1] - fe0[1], fe1[2] - fe0[2]};
        float len2 = dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2];
        if (len2 < 1e-3f)
            break;
        float invL = 1.0f / len2;
        float a00 = 0, a01 = 0, a11 = 0, b0[3] = {}, b1[3] = {};
        for (int i = 0; i < 16; ++i) {
            float t =
                ((hp[i][0] - fe0[0]) * dir[0] + (hp[i][1] - fe0[1]) * dir[1] + (hp[i][2] - fe0[2]) * dir[2]) * invL;
            t = std::clamp(t, 0.0f, 1.0f);
            int q = std::clamp(static_cast<int>(std::lround(t * 15.0f)), 0, 15);
            float w1 = static_cast<float>(kBc7Weight4[q]) * (1.0f / 64.0f);
            float w0 = 1.0f - w1;
            a00 += w0 * w0;
            a01 += w0 * w1;
            a11 += w1 * w1;
            for (int c = 0; c < 3; ++c) {
                b0[c] += w0 * hp[i][c];
                b1[c] += w1 * hp[i][c];
            }
        }
        float det = a00 * a11 - a01 * a01;
        if (det < 1e-4f)
            break;
        float invD = 1.0f / det;
        for (int c = 0; c < 3; ++c) {
            fe0[c] = std::clamp((a11 * b0[c] - a01 * b1[c]) * invD, 0.0f, 31743.0f);
            fe1[c] = std::clamp((a00 * b1[c] - a01 * b0[c]) * invD, 0.0f, 31743.0f);
        }
    }

    // Try all 4 one-subset BC6H modes:
    //   modeIdx 0: mode=0x03 (10-bit untransformed)
    //   modeIdx 1: mode=0x07 (11-bit base + 9-bit signed delta)
    //   modeIdx 2: mode=0x0B (12-bit base + 8-bit signed delta)
    //   modeIdx 3: mode=0x0F (16-bit base + 4-bit signed delta)
    struct ModeSpec {
        uint32_t modeBits;
        int epBits;
        int deltaBits;
        bool transformed;
    };
    static constexpr ModeSpec kModes[4] = {
        {0x03u, 10, 10, false}, {0x07u, 11, 9, true}, {0x0Bu, 12, 8, true}, {0x0Fu, 16, 4, true}};

    uint64_t bestErr = std::numeric_limits<uint64_t>::max();
    uint8_t bestBlock[16] = {};

    for (int m = 0; m < 4; ++m) {
        const auto& ms = kModes[m];
        const int epMask = (1 << ms.epBits) - 1;
        const int deltaMin = -(1 << (ms.deltaBits - 1));
        const int deltaMax = (1 << (ms.deltaBits - 1)) - 1;

        // Try both orientations (fe0->fe1 and fe1->fe0) so anchor swap works cleanly for delta modes
        for (int flip = 0; flip < 2; ++flip) {
            const float* src0 = flip ? fe1 : fe0;
            const float* src1 = flip ? fe0 : fe1;

            int q0[3], q1[3], rawDelta[3];
            bool fits = true;
            for (int c = 0; c < 3; ++c) {
                q0[c] = bc6hQuantizeU(static_cast<int>(std::lround(src0[c])), ms.epBits);
                q1[c] = bc6hQuantizeU(static_cast<int>(std::lround(src1[c])), ms.epBits);
                if (ms.transformed) {
                    int diff = q1[c] - q0[c];
                    if (diff < deltaMin || diff > deltaMax) {
                        fits = false;
                        break;
                    }
                    rawDelta[c] = diff & ((1 << ms.deltaBits) - 1);
                    // Hardware decode check: (q0 + signExtend(rawDelta)) & epMask
                    q1[c] = (q0[c] + signExtend(rawDelta[c], ms.deltaBits)) & epMask;
                } else {
                    rawDelta[c] = q1[c];
                }
            }
            if (!fits)
                continue;

            // Unquantize endpoints & build 16-entry palette in FP16 integer space
            int u0[3], u1[3];
            for (int c = 0; c < 3; ++c) {
                u0[c] = bc6hUnquantizeSpecU(q0[c], ms.epBits);
                u1[c] = bc6hUnquantizeSpecU(q1[c], ms.epBits);
            }
            int pal[16][3];
            for (int k = 0; k < 16; ++k) {
                for (int c = 0; c < 3; ++c) {
                    int interp = bc7Interp(u0[c], u1[c], kBc7Weight4[k]);
                    pal[k][c] = bc6hFinishUnquantizeU(interp);
                }
            }

            uint64_t err = 0;
            uint8_t idx[16];
            for (int i = 0; i < 16; ++i) {
                int64_t bD = std::numeric_limits<int64_t>::max();
                int bK = 0;
                for (int k = 0; k < 16; ++k) {
                    int64_t dr = hp[i][0] - pal[k][0];
                    int64_t dg = hp[i][1] - pal[k][1];
                    int64_t db = hp[i][2] - pal[k][2];
                    int64_t d2 = dr * dr + dg * dg + db * db;
                    if (d2 < bD) {
                        bD = d2;
                        bK = k;
                    }
                }
                err += static_cast<uint64_t>(bD);
                idx[i] = static_cast<uint8_t>(bK);
                if (err >= bestErr)
                    break;
            }
            if (err >= bestErr)
                continue;

            // Anchor pixel 0 MUST have MSB == 0 (idx[0] < 8)
            if (idx[0] >= 8) {
                if (ms.transformed) {
                    // For delta modes, the other flip orientation handles this!
                    continue;
                }
                for (int c = 0; c < 3; ++c)
                    std::swap(q0[c], rawDelta[c]);
                for (int i = 0; i < 16; ++i)
                    idx[i] = static_cast<uint8_t>(15 - idx[i]);
            }

            // Pack 128-bit BC6H block according to Khronos Data Format Spec §16.2 Table 122
            BitWriter128 bw;
            bw.write(ms.modeBits, 5);
            // Low 10 bits of base endpoints rw[9:0], gw[9:0], bw[9:0]
            bw.write(static_cast<uint32_t>(q0[0]) & 0x3FFu, 10);
            bw.write(static_cast<uint32_t>(q0[1]) & 0x3FFu, 10);
            bw.write(static_cast<uint32_t>(q0[2]) & 0x3FFu, 10);

            if (m == 0) {
                // Mode 0x03: rx[9:0], gx[9:0], bx[9:0]
                bw.write(static_cast<uint32_t>(rawDelta[0]) & 0x3FFu, 10);
                bw.write(static_cast<uint32_t>(rawDelta[1]) & 0x3FFu, 10);
                bw.write(static_cast<uint32_t>(rawDelta[2]) & 0x3FFu, 10);
            } else if (m == 1) {
                // Mode 0x07 (11+9): rx[8:0], rw[10], gx[8:0], gw[10], bx[8:0], bw[10]
                bw.write(static_cast<uint32_t>(rawDelta[0]) & 0x1FFu, 9);
                bw.write((static_cast<uint32_t>(q0[0]) >> 10) & 1u, 1);
                bw.write(static_cast<uint32_t>(rawDelta[1]) & 0x1FFu, 9);
                bw.write((static_cast<uint32_t>(q0[1]) >> 10) & 1u, 1);
                bw.write(static_cast<uint32_t>(rawDelta[2]) & 0x1FFu, 9);
                bw.write((static_cast<uint32_t>(q0[2]) >> 10) & 1u, 1);
            } else if (m == 2) {
                // Mode 0x0B (12+8): rx[7:0], rw[10:11] (MSB-first!), gx[7:0], gw[10:11], bx[7:0], bw[10:11]
                bw.write(static_cast<uint32_t>(rawDelta[0]) & 0xFFu, 8);
                bw.write(reverseBits((static_cast<uint32_t>(q0[0]) >> 10) & 0x3u, 2), 2);
                bw.write(static_cast<uint32_t>(rawDelta[1]) & 0xFFu, 8);
                bw.write(reverseBits((static_cast<uint32_t>(q0[1]) >> 10) & 0x3u, 2), 2);
                bw.write(static_cast<uint32_t>(rawDelta[2]) & 0xFFu, 8);
                bw.write(reverseBits((static_cast<uint32_t>(q0[2]) >> 10) & 0x3u, 2), 2);
            } else {
                // Mode 0x0F (16+4): rx[3:0], rw[10:15] (MSB-first!), gx[3:0], gw[10:15], bx[3:0], bw[10:15]
                bw.write(static_cast<uint32_t>(rawDelta[0]) & 0xFu, 4);
                bw.write(reverseBits((static_cast<uint32_t>(q0[0]) >> 10) & 0x3Fu, 6), 6);
                bw.write(static_cast<uint32_t>(rawDelta[1]) & 0xFu, 4);
                bw.write(reverseBits((static_cast<uint32_t>(q0[1]) >> 10) & 0x3Fu, 6), 6);
                bw.write(static_cast<uint32_t>(rawDelta[2]) & 0xFu, 4);
                bw.write(reverseBits((static_cast<uint32_t>(q0[2]) >> 10) & 0x3Fu, 6), 6);
            }

            bw.write(idx[0], 3);
            for (int i = 1; i < 16; ++i) {
                bw.write(idx[i], 4);
            }
            bestErr = err;
            bw.store(bestBlock);
            if (!ms.transformed)
                break; // Mode 0x03 doesn't need flip retry
        }
    }

    std::memcpy(out, bestBlock, 16);
}

} // namespace

#if defined(_WIN32)
#define BC_ENCODE_API __declspec(dllexport)
#else
#define BC_ENCODE_API
#endif

extern "C" {

// Encode linear float RGB/RGBA image -> resized -> optional ACEScg->Rec709 -> flipped -> mipmapped BC7 DDS DX10
// Returns 0 on success, non-zero on failure.
BC_ENCODE_API int bc_encode_dds_bc7(const char* out_path, const float* src_pixels, int src_w, int src_h,
                                    int src_channels, int dst_w, int dst_h, int convert_acescg, int is_srgb,
                                    int is_normal, int flip_y) {
    if (!out_path || !src_pixels || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0 ||
        (src_channels != 3 && src_channels != 4)) {
        return -1;
    }

    // 1. Normalize source into clean RGBA32F
    const size_t srcN = static_cast<size_t>(src_w) * src_h;
    std::vector<float> work(srcN * 4u);
    for (size_t i = 0; i < srcN; ++i) {
        float r = src_pixels[i * src_channels + 0];
        float g = src_pixels[i * src_channels + 1];
        float b = src_pixels[i * src_channels + 2];
        float a = (src_channels == 4) ? clamp01(src_pixels[i * 4 + 3]) : 1.0f;

        if (convert_acescg) {
            acesCgToLinearRec709(r, g, b);
        }
        if (is_normal) {
            // Map empty black (0,0,0) UV gutter background to neutral flat tangent normal (0.5, 0.5, 1.0)
            // BEFORE area resampling / mip generation so (-1,-1,-1) gutters never bleed into UV borders.
            const float cr = clamp01(r);
            const float cg = clamp01(g);
            const float cb = clamp01(b);
            if (cr < 0.05f && cg < 0.05f && cb < 0.10f) {
                r = 0.5f;
                g = 0.5f;
                b = 1.0f;
            } else {
                // Remove Lanczos ringing and unit-normalize tangent-space normal
                float nx = cr * 2.0f - 1.0f;
                float ny = cg * 2.0f - 1.0f;
                float nz = cb * 2.0f - 1.0f;
                float len = std::sqrt(nx * nx + ny * ny + nz * nz);
                if (len > 1e-5f) {
                    nx /= len;
                    ny /= len;
                    nz /= len;
                } else {
                    nx = 0.0f;
                    ny = 0.0f;
                    nz = 1.0f;
                }
                r = clamp01(nx * 0.5f + 0.5f);
                g = clamp01(ny * 0.5f + 0.5f);
                b = clamp01(nz * 0.5f + 0.5f);
            }
        } else {
            r = clamp01(r);
            g = clamp01(g);
            b = clamp01(b);
        }
        work[i * 4 + 0] = r;
        work[i * 4 + 1] = g;
        work[i * 4 + 2] = b;
        work[i * 4 + 3] = a;
    }

    // 2. Resample to target resolution (in linear space; normals unit-renormalized!)
    if (src_w != dst_w || src_h != dst_h) {
        work = resampleArea(work.data(), src_w, src_h, dst_w, dst_h, 4, is_normal != 0);
    }

    // 3. Flip rows vertically for OpenUSD bottom-left UV origin
    if (flip_y) {
        flipRowsInPlace(work.data(), dst_w, dst_h, 4);
    }

    // 4. Generate full mipmap chain and compress each mip to BC7
    const uint32_t mipLevels = computeMipCount(dst_w, dst_h);
    size_t totalBytes = 0;
    {
        int mw = dst_w, mh = dst_h;
        for (uint32_t m = 0; m < mipLevels; ++m) {
            totalBytes += static_cast<size_t>((mw + 3) / 4) * ((mh + 3) / 4) * 16u;
            mw = std::max(1, mw >> 1);
            mh = std::max(1, mh >> 1);
        }
    }

    std::vector<uint8_t> payload(totalBytes);
    size_t cursor = 0;
    int curW = dst_w, curH = dst_h;
    std::vector<float> curFloat = std::move(work);
    const bool isOpaque = (src_channels == 3) || (is_normal != 0);

    for (uint32_t m = 0; m < mipLevels; ++m) {
        const size_t n = static_cast<size_t>(curW) * curH;
        std::vector<uint8_t> q8(n * 4u);
        if (is_srgb) {
            for (size_t i = 0; i < n; ++i) {
                q8[i * 4 + 0] = linearToSrgb8(curFloat[i * 4 + 0]);
                q8[i * 4 + 1] = linearToSrgb8(curFloat[i * 4 + 1]);
                q8[i * 4 + 2] = linearToSrgb8(curFloat[i * 4 + 2]);
                q8[i * 4 + 3] = isOpaque ? 255u : linearToUnorm8(curFloat[i * 4 + 3]);
            }
        } else {
            for (size_t i = 0; i < n; ++i) {
                q8[i * 4 + 0] = linearToUnorm8(curFloat[i * 4 + 0]);
                q8[i * 4 + 1] = linearToUnorm8(curFloat[i * 4 + 1]);
                q8[i * 4 + 2] = linearToUnorm8(curFloat[i * 4 + 2]);
                q8[i * 4 + 3] = isOpaque ? 255u : linearToUnorm8(curFloat[i * 4 + 3]);
            }
        }

        const int bxCount = (curW + 3) / 4;
        const int byCount = (curH + 3) / 4;
        for (int by = 0; by < byCount; ++by) {
            for (int bx = 0; bx < bxCount; ++bx) {
                uint8_t blk[16][4];
                for (int y = 0; y < 4; ++y) {
                    const int sy = std::min(by * 4 + y, curH - 1);
                    for (int x = 0; x < 4; ++x) {
                        const int sx = std::min(bx * 4 + x, curW - 1);
                        const size_t idx = (static_cast<size_t>(sy) * curW + sx) * 4u;
                        blk[y * 4 + x][0] = q8[idx + 0];
                        blk[y * 4 + x][1] = q8[idx + 1];
                        blk[y * 4 + x][2] = q8[idx + 2];
                        blk[y * 4 + x][3] = q8[idx + 3];
                    }
                }
                encodeBc7Block(blk, isOpaque, payload.data() + cursor);
                cursor += 16u;
            }
        }

        if (m + 1 < mipLevels) {
            int nextW = 1, nextH = 1;
            curFloat = downsample2x2(curFloat.data(), curW, curH, nextW, nextH, 4, is_normal != 0);
            curW = nextW;
            curH = nextH;
        }
    }

    const uint32_t dxgiFmt = is_srgb ? 99u : 98u; // BC7_UNORM_SRGB or BC7_UNORM
    return writeDdsDx10File(out_path, static_cast<uint32_t>(dst_w), static_cast<uint32_t>(dst_h), mipLevels, dxgiFmt,
                            16u, payload)
               ? 0
               : -2;
}

// Encode single-channel scalar float [0,1] image -> resized -> flipped -> mipmapped BC4_UNORM DDS DX10
BC_ENCODE_API int bc_encode_dds_bc4(const char* out_path, const float* src_pixels, int src_w, int src_h, int dst_w,
                                    int dst_h, int flip_y) {
    if (!out_path || !src_pixels || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) {
        return -1;
    }

    const size_t srcN = static_cast<size_t>(src_w) * src_h;
    std::vector<float> work(srcN);
    for (size_t i = 0; i < srcN; ++i) {
        work[i] = clamp01(src_pixels[i]);
    }

    if (src_w != dst_w || src_h != dst_h) {
        work = resampleArea(work.data(), src_w, src_h, dst_w, dst_h, 1, false);
    }

    if (flip_y) {
        flipRowsInPlace(work.data(), dst_w, dst_h, 1);
    }

    const uint32_t mipLevels = computeMipCount(dst_w, dst_h);
    size_t totalBytes = 0;
    {
        int mw = dst_w, mh = dst_h;
        for (uint32_t m = 0; m < mipLevels; ++m) {
            totalBytes += static_cast<size_t>((mw + 3) / 4) * ((mh + 3) / 4) * 8u;
            mw = std::max(1, mw >> 1);
            mh = std::max(1, mh >> 1);
        }
    }

    std::vector<uint8_t> payload(totalBytes);
    size_t cursor = 0;
    int curW = dst_w, curH = dst_h;
    std::vector<float> curFloat = std::move(work);

    for (uint32_t m = 0; m < mipLevels; ++m) {
        const size_t n = static_cast<size_t>(curW) * curH;
        std::vector<uint8_t> q8(n);
        for (size_t i = 0; i < n; ++i) {
            q8[i] = linearToUnorm8(curFloat[i]);
        }

        const int bxCount = (curW + 3) / 4;
        const int byCount = (curH + 3) / 4;
        for (int by = 0; by < byCount; ++by) {
            for (int bx = 0; bx < bxCount; ++bx) {
                uint8_t blk[16];
                for (int y = 0; y < 4; ++y) {
                    const int sy = std::min(by * 4 + y, curH - 1);
                    for (int x = 0; x < 4; ++x) {
                        const int sx = std::min(bx * 4 + x, curW - 1);
                        blk[y * 4 + x] = q8[static_cast<size_t>(sy) * curW + sx];
                    }
                }
                encodeBc4Block(blk, payload.data() + cursor);
                cursor += 8u;
            }
        }

        if (m + 1 < mipLevels) {
            int nextW = 1, nextH = 1;
            curFloat = downsample2x2(curFloat.data(), curW, curH, nextW, nextH, 1, false);
            curW = nextW;
            curH = nextH;
        }
    }

    return writeDdsDx10File(out_path, static_cast<uint32_t>(dst_w), static_cast<uint32_t>(dst_h), mipLevels,
                            80u /* DXGI_FORMAT_BC4_UNORM */, 8u, payload)
               ? 0
               : -2;
}

// Encode HDR linear RGB float image -> resized -> optional ACEScg->Rec709 -> optional flip -> mipmapped BC6H_UF16 DDS DX10
BC_ENCODE_API int bc_encode_dds_bc6h(const char* out_path, const float* src_pixels, int src_w, int src_h,
                                     int src_channels, int dst_w, int dst_h, int convert_acescg, int flip_y) {
    if (!out_path || !src_pixels || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0 ||
        (src_channels != 3 && src_channels != 4)) {
        return -1;
    }

    const size_t srcN = static_cast<size_t>(src_w) * src_h;
    std::vector<float> work(srcN * 3u);
    for (size_t i = 0; i < srcN; ++i) {
        float r = clampNonNeg(src_pixels[i * src_channels + 0]);
        float g = clampNonNeg(src_pixels[i * src_channels + 1]);
        float b = clampNonNeg(src_pixels[i * src_channels + 2]);
        if (convert_acescg) {
            acesCgToLinearRec709(r, g, b);
        }
        work[i * 3 + 0] = std::min(r, 65504.0f);
        work[i * 3 + 1] = std::min(g, 65504.0f);
        work[i * 3 + 2] = std::min(b, 65504.0f);
    }

    if (src_w != dst_w || src_h != dst_h) {
        work = resampleArea(work.data(), src_w, src_h, dst_w, dst_h, 3, false);
    }

    if (flip_y) {
        flipRowsInPlace(work.data(), dst_w, dst_h, 3);
    }

    const uint32_t mipLevels = computeMipCount(dst_w, dst_h);
    size_t totalBytes = 0;
    {
        int mw = dst_w, mh = dst_h;
        for (uint32_t m = 0; m < mipLevels; ++m) {
            totalBytes += static_cast<size_t>((mw + 3) / 4) * ((mh + 3) / 4) * 16u;
            mw = std::max(1, mw >> 1);
            mh = std::max(1, mh >> 1);
        }
    }

    std::vector<uint8_t> payload(totalBytes);
    size_t cursor = 0;
    int curW = dst_w, curH = dst_h;
    std::vector<float> curFloat = std::move(work);

    for (uint32_t m = 0; m < mipLevels; ++m) {
        const int bxCount = (curW + 3) / 4;
        const int byCount = (curH + 3) / 4;
        for (int by = 0; by < byCount; ++by) {
            for (int bx = 0; bx < bxCount; ++bx) {
                float blk[16][3];
                for (int y = 0; y < 4; ++y) {
                    const int sy = std::min(by * 4 + y, curH - 1);
                    for (int x = 0; x < 4; ++x) {
                        const int sx = std::min(bx * 4 + x, curW - 1);
                        const size_t idx = (static_cast<size_t>(sy) * curW + sx) * 3u;
                        blk[y * 4 + x][0] = curFloat[idx + 0];
                        blk[y * 4 + x][1] = curFloat[idx + 1];
                        blk[y * 4 + x][2] = curFloat[idx + 2];
                    }
                }
                encodeBc6hBlock(blk, payload.data() + cursor);
                cursor += 16u;
            }
        }

        if (m + 1 < mipLevels) {
            int nextW = 1, nextH = 1;
            curFloat = downsample2x2(curFloat.data(), curW, curH, nextW, nextH, 3, false);
            curW = nextW;
            curH = nextH;
        }
    }

    return writeDdsDx10File(out_path, static_cast<uint32_t>(dst_w), static_cast<uint32_t>(dst_h), mipLevels,
                            95u /* DXGI_FORMAT_BC6H_UF16 */, 16u, payload)
               ? 0
               : -2;
}

// Self-test helper: encode a single Mode 1 partition with subset 0 = (255,0,0), subset 1 = (0,0,255)
int bc_selftest_mode1_partition(const char* out_path, int partition) {
    if (!out_path || partition < 0 || partition >= 64)
        return -1;
    Mode1Result r{};
    r.partition = static_cast<uint8_t>(partition);
    // subset 0: red (63,0,0), p=1 -> 255, 2, 2
    r.ep[0][0] = 63;
    r.ep[0][1] = 0;
    r.ep[0][2] = 0;
    r.ep[1][0] = 63;
    r.ep[1][1] = 0;
    r.ep[1][2] = 0;
    r.p[0] = 0;
    // subset 1: blue (0,0,63), p=0
    r.ep[2][0] = 0;
    r.ep[2][1] = 0;
    r.ep[2][2] = 63;
    r.ep[3][0] = 0;
    r.ep[3][1] = 0;
    r.ep[3][2] = 63;
    r.p[1] = 0;
    for (int i = 0; i < 16; ++i)
        r.idx[i] = 0;
    std::vector<uint8_t> payload(16);
    packBc7Mode1(r, payload.data());
    return writeDdsDx10File(out_path, 4, 4, 1, 98u, 16u, payload) ? 0 : -2;
}

} // extern "C"
