#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace pg {

constexpr int kOcrGridW = 12;
constexpr int kOcrGridH = 16;
constexpr int kOcrExtraFeats = 16;
constexpr int kOcrFeatDim = kOcrGridW * kOcrGridH + kOcrExtraFeats; // 208
constexpr int kOcrHiddenDim = 96;
constexpr int kOcrNumClasses = 36; // '0'..'9', 'A'..'Z'

inline char ocrClassToChar(int idx) {
    if (idx >= 0 && idx < 10) return static_cast<char>('0' + idx);
    if (idx >= 10 && idx < 36) return static_cast<char>('A' + (idx - 10));
    return '?';
}

inline int ocrCharToClass(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'Z') return 10 + (c - 'A');
    if (c >= 'a' && c <= 'z') return 10 + (c - 'a');
    return -1;
}

// Extracts 208 normalized features from a tight grayscale character patch (dark ink on brighter bg).
// Identical implementation is shared by offline CoreText trainer and on-MGU inference.
inline void extractCharFeatures(const uint8_t *patch,
                                uint32_t w,
                                uint32_t h,
                                std::array<float, kOcrFeatDim> &out) {
    out.fill(0.0f);
    if (!patch || w < 2 || h < 4) return;

    // 1. Robust [p10..p90] luma normalization inside the character crop
    uint32_t hist[256] = {};
    const uint32_t total = w * h;
    for (uint32_t i = 0; i < total; i++) hist[patch[i]]++;

    uint32_t loTarget = std::max<uint32_t>(1, total / 10);
    uint32_t hiTarget = std::max<uint32_t>(1, (total * 9) / 10);
    uint32_t acc = 0;
    int p10 = 0, p90 = 255;
    bool gotLo = false;
    for (int v = 0; v < 256; v++) {
        acc += hist[v];
        if (!gotLo && acc >= loTarget) { p10 = v; gotLo = true; }
        if (acc >= hiTarget) { p90 = v; break; }
    }
    const float denom = std::max(24.0f, static_cast<float>(p90 - p10));

    // 2. Aspect-preserving resample into 12x16 grid
    const int targetH = kOcrGridH;
    int targetW = static_cast<int>(std::lround(static_cast<double>(targetH) * w / static_cast<double>(h)));
    targetW = std::max(3, std::min(kOcrGridW, targetW));
    const int offsetX = (kOcrGridW - targetW) / 2;

    float grid[kOcrGridH][kOcrGridW] = {};
    for (int gy = 0; gy < kOcrGridH; gy++) {
        float sy0 = (static_cast<float>(gy) * h) / static_cast<float>(targetH);
        float sy1 = (static_cast<float>(gy + 1) * h) / static_cast<float>(targetH);
        int iy0 = std::max(0, static_cast<int>(std::floor(sy0)));
        int iy1 = std::min<int>(static_cast<int>(h), std::max(iy0 + 1, static_cast<int>(std::ceil(sy1))));

        for (int tx = 0; tx < targetW; tx++) {
            float sx0 = (static_cast<float>(tx) * w) / static_cast<float>(targetW);
            float sx1 = (static_cast<float>(tx + 1) * w) / static_cast<float>(targetW);
            int ix0 = std::max(0, static_cast<int>(std::floor(sx0)));
            int ix1 = std::min<int>(static_cast<int>(w), std::max(ix0 + 1, static_cast<int>(std::ceil(sx1))));

            float sum = 0.0f;
            int cnt = 0;
            for (int y = iy0; y < iy1; y++) {
                const uint8_t *row = patch + static_cast<size_t>(y) * w;
                for (int x = ix0; x < ix1; x++) {
                    float ink = (static_cast<float>(p90) - static_cast<float>(row[x])) / denom;
                    if (ink < 0.0f) ink = 0.0f;
                    if (ink > 1.0f) ink = 1.0f;
                    sum += ink;
                    cnt++;
                }
            }
            float val = cnt ? (sum / static_cast<float>(cnt)) : 0.0f;
            grid[gy][offsetX + tx] = val;
        }
    }

    for (int gy = 0; gy < kOcrGridH; gy++) {
        for (int gx = 0; gx < kOcrGridW; gx++) {
            out[gy * kOcrGridW + gx] = grid[gy][gx] * 2.0f - 1.0f; // scale [-1, +1]
        }
    }

    // 3. Geometric & structural shape features [192..207]
    const int base = kOcrGridW * kOcrGridH;
    float aspect = std::min(1.4f, std::max(0.1f, static_cast<float>(w) / static_cast<float>(h)));
    out[base + 0] = aspect;

    float totalInk = 0.0f;
    float hBand[4] = {};
    float vStrip[4] = {};
    for (int gy = 0; gy < kOcrGridH; gy++) {
        for (int gx = 0; gx < kOcrGridW; gx++) {
            float v = grid[gy][gx];
            totalInk += v;
            hBand[gy / 4] += v;
            vStrip[gx / 3] += v;
        }
    }
    out[base + 1] = totalInk / (kOcrGridW * kOcrGridH);
    for (int i = 0; i < 4; i++) out[base + 2 + i] = hBand[i] / (4.0f * kOcrGridW);
    for (int i = 0; i < 4; i++) out[base + 6 + i] = vStrip[i] / (3.0f * kOcrGridH);

    // Center hole emptiness (4x6 center vs surround)
    float centerInk = 0.0f;
    for (int gy = 5; gy < 11; gy++) {
        for (int gx = 4; gx < 8; gx++) centerInk += grid[gy][gx];
    }
    out[base + 10] = centerInk / 24.0f;

    // Diagonal balance (main diag vs anti-diag across tight targetW)
    float dMain = 0.0f, dAnti = 0.0f;
    for (int i = 0; i < 16; i++) {
        int gxA = offsetX + (i * targetW) / 16;
        int gxB = offsetX + ((15 - i) * targetW) / 16;
        gxA = std::max(0, std::min(kOcrGridW - 1, gxA));
        gxB = std::max(0, std::min(kOcrGridW - 1, gxB));
        dMain += grid[i][gxA];
        dAnti += grid[i][gxB];
    }
    out[base + 11] = (dMain - dAnti) / 16.0f;

    // Equator (y=7,8) & upper-mid (y=4) transition counts (normalized)
    auto countTransitions = [&](int y) {
        int tr = 0;
        bool prev = false;
        for (int gx = 0; gx < kOcrGridW; gx++) {
            bool cur = grid[y][gx] > 0.45f;
            if (cur != prev) tr++;
            prev = cur;
        }
        return static_cast<float>(tr) / 6.0f;
    };
    out[base + 12] = 0.5f * (countTransitions(7) + countTransitions(8));
    out[base + 13] = 0.5f * (countTransitions(3) + countTransitions(12));

    // Quadrant differences: top-left vs bot-right, upper-half vs lower-half
    float tl = 0, br = 0, upper = 0, lower = 0;
    for (int gy = 0; gy < 8; gy++) {
        for (int gx = 0; gx < 6; gx++) tl += grid[gy][gx];
        for (int gx = 0; gx < 12; gx++) upper += grid[gy][gx];
    }
    for (int gy = 8; gy < 16; gy++) {
        for (int gx = 6; gx < 12; gx++) br += grid[gy][gx];
        for (int gx = 0; gx < 12; gx++) lower += grid[gy][gx];
    }
    out[base + 14] = (upper - lower) / 96.0f;
    out[base + 15] = (tl - br) / 48.0f;
}

} // namespace pg
